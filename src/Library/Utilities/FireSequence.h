//////////////////////////////////////////////////////////////////////
//
//  FireSequence.h - Canonical Phase-C fire sequence contract
//
//  Defines the sealed fire sequence manifest (FireSequenceManifest),
//  scene-to-simulation time mapping, OpenVDB and native simulation-cache
//  frame loading, deterministic OpenVDB UUID canonicalization, and
//  transactional frame preparation with render leases
//  (FireSequencePreparationController).
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#ifndef FIRE_SEQUENCE_
#define FIRE_SEQUENCE_

#include "RISECBOR64.h"

#include <array>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace RISE
{
	namespace Simulation { class CacheSnapshot; struct GridFrame; }
	namespace Implementation
	{
		// The fire solver's native cache (simulation M2 track C): producer and
		// version of a cache written by the registered fire solver, and the
		// format of its per-frame receipt.  Its physical records are a sequence
		// envelope without a frame list (LoadFrameTemplate); fire_medium reads
		// such a cache directly (AttachCache).
		constexpr const char* FireMethaneSolverId = "fire.methane";
		// Version 3 (docs/SIMULATION_SOLVER_CONTRACT.md section 13): the pre-pilot rim-ignition
		// witness is a product fraction of 1e-6 (FireCase::RimIgnitionProductWitness), so
		// every fire key changed.  Caches of versions 1 and 2 use the same grid and receipt
		// formats: stale for baking (the version is in the key), still playable.
		// Version 4 (docs/FIRE_SMOKE_STATUS.md, "Fire solver version 4"): the fire tables, records,
		// optics, sequence and schema sources compile with strict IEEE arithmetic instead
		// of fast-math (docs/BUILD_FLAGS.md), so their bytes no longer depend on the LTO
		// mode; the solver's results move by rounding.  Version 3 caches stay playable.
		// Version 5 (docs/FIRE_SMOKE_SOOT_LSP_ANALYSIS.md, docs/SIMULATION_SOLVER_CONTRACT.md):
		// promotes the O2-free LSP rich-window soot closure (A_f = 0.68 m^3/(kg*s), CH4+CO2->2C+2H2O,
		// mixing-capped Lee-Thring-Beer oxidation at d_p = 20 nm, soot_radiative_fraction_cap = 0.45,
		// soot_self_absorption = 2) to the fire.methane default and hashes active soot closure
		// lineage into FireCase::caseRecordId and sourceInputIdentity_.  Versions 1..4 stay playable.
		// Version 6 (docs/SIMULATION_SOLVER_CONTRACT.md, "Fire solver version 6"): the native frame is
		// built from the solver fields without OpenVDB (FireRun::BuildProductionTemporalGridFrame), so
		// fire.methane bakes on every platform.  The payload bytes are those of version 5 (an OpenVDB
		// build checks the identity on every frame); the receipt (frame.v2) names the payload's
		// SHA-256 instead of a legacy VDB file.  Versions 1..5 stay playable with frame.v1 receipts.
		constexpr const char* FireMethaneSolverVersion = "6";
		inline bool FireMethaneSolverCacheVersionPlayable(const std::string& version)
			{ return version=="1" || version=="2" || version=="3" || version=="4" || version=="5" ||
				version==FireMethaneSolverVersion; }
		//! Frame receipts: v1 (versions 1..5) names the legacy VDB frame and its SHA-256; v2
		//! (version 6 on) carries the SHA-256 of the grid.v1 payload itself.
		constexpr const char* FireMethaneFrameReceiptFormat = "rise.fire.methane.frame.v1";
		constexpr const char* FireMethaneFrameReceiptFormatV2 = "rise.fire.methane.frame.v2";
		inline bool FireMethaneSolverVersionUsesReceiptV2(const std::string& version)
			{ return version==FireMethaneSolverVersion; }

		//! Fire sequence schema versions (docs/MULTI_SIMULATION_MOLECULAR_INTERACTION.md, decision 2):
		//! 1 = dry fire.methane OpenVDB sequences (frozen); 2 = fire.premixed spectral chem SPDs;
		//! 3 = native multiphase sequences: grid.v1 frames, carried only by a native simulation
		//! cache (the frame template in its physical records), and an optional "steam" channel.
		constexpr std::uint64_t FireSequenceSchemaDry = 1u;
		constexpr std::uint64_t FireSequenceSchemaPremixed = 2u;
		constexpr std::uint64_t FireSequenceSchemaMultiphase = 3u;

		// Opt-in premixed gas burner solver (docs/PREMIXED_BURNER_SOLVER_DESIGN.md).
		// Uses schema_version = 2 manifests and premixed_spectral_chem_preview_v1 SPDs,
		// leaving schema_version = 1 (fire.methane) bit-for-bit untouched.
		constexpr const char* FirePremixedSolverId = "fire.premixed";
		constexpr const char* FirePremixedSolverVersion = "1";
		constexpr const char* FirePremixedChemRecordKind = "premixed_spectral_chem_preview_v1";

		//! Piecewise-linear spectral power distribution for one chemiluminescence band
		//! (wavelengths in nm, strictly increasing within [380, 780] nm; non-negative weights).
		struct FireSequenceChemBandSPD
		{
			std::vector<double> wavelengthsNM;
			std::vector<double> weights;
			bool IsPopulated() const
			{
				return wavelengthsNM.size() >= 2u && wavelengthsNM.size() == weights.size();
			}
		};

		//! Serializes the running renderer's canonical build identity (CBOR64)
		//! and its SHA-256 hex digest.
		bool CurrentRendererBuildIdentity(
			RISECBOR64::Bytes& bytes,std::string& identity );
		// OpenVDB writes a random archive UUID even when every grid byte is
		// identical.  Sequence frames use a content-derived UUID so r54's
		// cross-thread whole-file digest requirement is meaningful.
		bool CanonicalizeOpenVDBFileIdentity(
			const std::string& path,
			std::string& error );

		//! Affine mapping t_sim = simulationTimeOrigin + sceneToSimulationScale *
		//! (t_scene - sceneTimeOrigin) with uniform frame cadence frameStepSeconds (s).
		struct FireSequenceTimeMap
		{
			double simulationTimeOrigin = 0.0;
			double sceneToSimulationScale = 0.0;
			double sceneTimeOrigin = 0.0;
			double frameStepSeconds = 0.0;
			std::int64_t firstFrameIndex = 0;
		};

		//! Schema and world-space lattice metadata (meters, dimensions, voxel sizes,
		//! core face bounds [minX,minY,minZ,maxX,maxY,maxZ], background) for one channel.
		struct FireSequenceChannelDescriptor
		{
			std::string name;
			std::string valueType;
			std::string units;
			std::string temporalSemantics;
			std::array<std::uint64_t,3> dimensions{{0,0,0}};
			std::array<double,3> originMeters{{0,0,0}};
			std::array<double,3> voxelSizeMeters{{0,0,0}};
			std::array<double,6> coreFaceBoundsMeters{{0,0,0,0,0,0}};
			std::vector<double> background;
		};

		//! One contiguous frame entry: signed ordinal, safe relative VDB path,
		//! and lowercase 64-hex whole-file SHA-256 digest.
		struct FireSequenceFrameDescriptor
		{
			std::int64_t index = 0;
			std::string relativePath;
			std::string sha256;
		};

		//! Result of MapSceneTime(): resolved base frame, evaluation time (s),
		//! advection offset from base frame (s), and whether "hold" clamped it.
		struct FireSequenceMappedTime
		{
			std::int64_t baseFrameIndex = 0;
			double simulationTime = 0.0;
			double baseFrameTime = 0.0;
			double advectionOffsetSeconds = 0.0;
			bool held = false;
		};

		//! Dense double-precision renderer projection for one channel (linear index
		//! x + nx*(y + ny*z); interleaved 3-tuples when vectorValues is true).
		struct FireSequenceDenseChannel
		{
			std::string name;
			bool vectorValues = false;
			std::array<std::uint64_t,3> dimensions{{0,0,0}};
			std::vector<double> values;
			double minimum = 0.0;
			double maximum = 0.0;
			//! The channel's declared background (first component): the value a
			//! renderer's trilinear lookup takes beyond the lattice's outer voxel
			//! centres (FIRE_SMOKE_DESIGN.md §7.2.3: T_inf for temperature, 0 for
			//! the mass and source channels).  NaN until a loader fills it, so a dense
			//! channel built without one is refused by the medium (not read as 0).
			double background = std::numeric_limits<double>::quiet_NaN();
		};

		//! Validated dense frame state ready for medium installation.
		//! available is false only for unpopulated frames in an incomplete native cache.
		struct FireSequencePreparedFrame
		{
			std::int64_t frameIndex = 0;
			std::string wholeFileSha256;
			std::map<std::string,FireSequenceDenseChannel> channels;
			bool available = true;
			std::string coverageDigest;
			// Opt-in schema_version = 2 premixed spectral chem SPDs & exact 2-pt Gauss quadrature.
			// Empty / false for all schema_version = 1 (fire.methane) frames.
			std::array<FireSequenceChemBandSPD,3> chemBandSPDs;
			bool exactChemQuadrature = false;
		};

		//! Validated fire sequence manifest supporting both sealed canonical CBOR64
		//! envelopes (OpenVDB frames) and attached native Simulation::CacheSnapshot caches.
		//! Enforces SHA-256 binding of all embedded records, case-record reproduction,
		//! lattice/velocity-halo invariants, and predictive qualification preflight.
		class FireSequenceManifest
		{
			bool valid_ = false;
			std::shared_ptr<const Simulation::CacheSnapshot> native_;
			std::string nativeDirectory_, originalManifestPath_, envelopeDigest_, qualifiedGeneration_;
			bool needsImport_ = false;

			bool ResolveImportedFrame(std::int64_t index,std::string& error);
			bool AttachCache(const std::string& directory, std::string& error);
			bool LoadNativeFrame(std::int64_t frameIndex, FireSequencePreparedFrame& frame,
				std::string& error) const;
			bool ReadVDBFrame(std::int64_t frameIndex, FireSequencePreparedFrame* dense,
				Simulation::GridFrame* grid, std::string& error) const;
			bool ReadVDBPath(const std::string& path, const std::string& sha256, std::int64_t frameIndex,
				FireSequencePreparedFrame* dense, Simulation::GridFrame* grid, std::string& error) const;
			bool LoadEnvelope(const RISECBOR64::Bytes& envelope, const std::string& manifestDirectory,
				bool frameTemplate, std::string& error);
			bool AttachSolverCache(const std::shared_ptr<Simulation::CacheSnapshot>& snapshot,
				const std::string& directory, std::string& error);
			bool frameTemplate_ = false;
			std::string sequenceId_;
			std::string manifestDirectory_;
			std::string sourceKind_;
			std::string physicalMapping_;
			std::string sourceQualification_;
			std::string caseRecordId_;
			double referenceHeatReleaseRateW_ = 0.0;
			std::string producerBuildId_;
			std::vector<std::string> gateEvidenceIds_;
			FireSequenceTimeMap timeMap_;
			std::string endPolicy_;
			double velocityHaloWidthMeters_ = 0.0;
			std::string outsideHaloPolicy_;
			double temperatureDomainMinimumK_ = 0.0;
			double temperatureDomainMaximumK_ = 0.0;
			std::vector<FireSequenceChannelDescriptor> channels_;
			std::vector<FireSequenceFrameDescriptor> frames_;
			double sceneUnitMeters_ = 0.0;
			std::array<double,3> sceneTranslation_{{0,0,0}};
			RISECBOR64::Bytes opticalRecord_;
			std::map<std::string,RISECBOR64::Bytes> embeddedRecords_;
			RISECBOR64::Bytes canonicalPayload_;
			bool hasChemChannels_ = false;
			std::uint64_t schemaVersion_ = 1u;
			std::string frameEncoding_;
			std::array<std::array<double,2>,3> chemNormalizationIntervalsNM_{{
				{{0.0,0.0}},{{0.0,0.0}},{{0.0,0.0}} }};
			std::array<FireSequenceChemBandSPD,3> chemBandSPDs_;
			bool exactChemQuadrature_ = false;

		public:
			//! Decodes and cryptographically validates a canonical {payload, sequence_id}
			//! CBOR64 manifest envelope. Resets *this on failure.
			bool LoadCanonicalEnvelope(
				const RISECBOR64::Bytes& envelope,
				const std::string& manifestDirectory,
				std::string& error );
			//! Opens either a sealed sequence manifest file (auto-importing frame 0 when a
			//! resolver is registered) or a native cache manifest.cbor directory.
			bool LoadPlaybackFile(const std::string& path, std::string& error);
			//! A sequence envelope without frames ("frames", "frame_count",
			//! "first_frame_index", "last_frame_index" absent), every other field
			//! as LoadCanonicalEnvelope checks it.  The result is not playable
			//! (IsValid() stays false) but exposes the records, channels and time
			//! map, and converts VDB files with LoadVDBFileGrid.
			bool LoadFrameTemplate(const RISECBOR64::Bytes& envelope, std::string& error);
			bool IsFrameTemplate() const { return frameTemplate_; }
			//! One OpenVDB frame file with this sequence's channels, converted
			//! exactly as the legacy import converts a manifest frame.
			bool LoadVDBFileGrid(const std::string& path, const std::string& sha256,
				Simulation::GridFrame& grid, std::string& error) const;
			bool IsNativeCache() const { return static_cast<bool>(native_); }
			//! True when valid and (for native caches) all authored frames are sealed.
			bool IsComplete() const;
			//! Verifies predictive qualification and pins the complete native cache generation.
			//! An imported cache is checked against its original sealed VDB preimage; a fire
			//! solver cache (producer fire.methane) needs a sealed, predictive, evidence-bearing
			//! cache description and every frame to decode.  Fails if unqualified or incomplete.
			bool PreflightPredictive(std::string& error);
			void ReleasePredictiveGeneration() { qualifiedGeneration_.clear(); }
			//! Re-opens a native cache snapshot for frame `index`, verifying predictive generation
			//! lock and triggering on-demand single-frame import if needed.
			bool AcquirePlaybackSnapshot(std::int64_t index, FireSequenceManifest& snapshot,
				std::string& error) const;
			//! Returns the active cache snapshot digest when native, else SequenceId().
			const std::string& CoverageDigest() const;
			//! Reads one unimported OpenVDB frame directly into a native Simulation::GridFrame.
			bool LoadSourceGrid(std::int64_t index, Simulation::GridFrame& grid, std::string& error) const;
			//! Maps sceneTime (s) into simulation time and base frame index using endPolicy_
			//! ("error" rejects outside [t0, end); "hold" clamps and sets mapped.held).
			bool MapSceneTime(
				double sceneTime,
				FireSequenceMappedTime& mapped,
				std::string& error ) const;
			//! Loads and validates frameIndex into a dense renderer frame (from native cache
			//! if attached, otherwise directly from OpenVDB).
			bool LoadFrame(
				std::int64_t frameIndex,
				FireSequencePreparedFrame& frame,
				std::string& error ) const;
			//! Verifies every frame in the sequence can be decoded and satisfies channel invariants.
			bool PreflightAllFrames( std::string& error ) const;

			bool IsValid() const { return valid_; }
			const std::string& SequenceId() const { return sequenceId_; }
			const std::string& CaseRecordId() const { return caseRecordId_; }
			double ReferenceHeatReleaseRateW() const { return referenceHeatReleaseRateW_; }
			const std::string& SourceKind() const { return sourceKind_; }
			const std::string& PhysicalMapping() const { return physicalMapping_; }
			const std::string& SourceQualification() const { return sourceQualification_; }
			const std::string& ProducerBuildId() const { return producerBuildId_; }
			const std::vector<std::string>& GateEvidenceIds() const { return gateEvidenceIds_; }
			const std::vector<FireSequenceFrameDescriptor>& Frames() const { return frames_; }
			const std::vector<FireSequenceChannelDescriptor>& Channels() const { return channels_; }
			double SceneUnitMeters() const { return sceneUnitMeters_; }
			const std::array<double,3>& SceneTranslation() const { return sceneTranslation_; }
			const RISECBOR64::Bytes& OpticalRecord() const { return opticalRecord_; }
			const RISECBOR64::Bytes* EmbeddedRecord( const std::string& name ) const
			{
				const auto found = embeddedRecords_.find(name);
				return found == embeddedRecords_.end() ? nullptr : &found->second;
			}
			const std::string& EndPolicy() const { return endPolicy_; }
			double VelocityHaloWidthMeters() const { return velocityHaloWidthMeters_; }
			double TemperatureDomainMinimumK() const { return temperatureDomainMinimumK_; }
			double TemperatureDomainMaximumK() const { return temperatureDomainMaximumK_; }
			const std::string& OutsideHaloPolicy() const { return outsideHaloPolicy_; }
			const FireSequenceTimeMap& TimeMap() const { return timeMap_; }
			bool HasChemChannels() const { return hasChemChannels_; }
			std::uint64_t SchemaVersion() const { return schemaVersion_; }
			//! "openvdb-v1" (schema_version 1 and 2) or "grid.v1" (schema_version 3).
			const std::string& FrameEncoding() const { return frameEncoding_; }
			bool ExactChemQuadrature() const { return exactChemQuadrature_; }
			const std::array<FireSequenceChemBandSPD,3>& ChemBandSPDs() const { return chemBandSPDs_; }
			const std::array<std::array<double,2>,3>& ChemNormalizationIntervalsNM() const
			{
				return chemNormalizationIntervalsNM_;
			}

			//! Build canonical premixed_spectral_chem_preview_v1 band SPDs (CH*, C2* Swan, CO2* visible)
			//! normalized on [380, 460], [450, 620], and [380, 600] nm respectively.
			static std::array<FireSequenceChemBandSPD,3> BuildPremixedChemBandSPDs();
			static std::array<std::array<double,2>,3> PremixedChemIntervalsNM();
			static bool BuildPremixedChemRecordV1( RISECBOR64::Bytes& outBytes, std::string& error );
		};

		//! Scene-time shutter interval (s) hashed into the prepared-input identity and
		//! validated when velocity motion blur is active (requires open <= close).
		struct FireSequenceRenderTimeSupport
		{
			double nominalSceneTime = 0.0;
			double shutterOpenSceneTime = 0.0;
			double shutterCloseSceneTime = 0.0;
		};

		//! One transactional owner for a sequence's immutable frame state.  Prepare
		//! is the only swap path; a render lease prevents swaps and verifies that
		//! the generation and prepared-input identity remain stable until release.
		class FireSequencePreparationController
		{
		public:
			class RenderLease
			{
				friend class FireSequencePreparationController;
				FireSequencePreparationController* owner_ = nullptr;
				std::uint64_t generation_ = 0;
				std::string preparedInputId_;
				explicit RenderLease( FireSequencePreparationController& owner );
			public:
				RenderLease() = default;
				RenderLease( RenderLease&& other ) noexcept;
				RenderLease& operator=( RenderLease&& other ) noexcept;
				~RenderLease();
				RenderLease( const RenderLease& ) = delete;
				RenderLease& operator=( const RenderLease& ) = delete;
				bool IsValid() const { return owner_ != nullptr; }
				bool StateStayedFrozen() const;
			};

		private:
			const FireSequenceManifest* manifest_ = nullptr;
			mutable std::mutex mutex_;
			std::shared_ptr<const FireSequencePreparedFrame> frame_;
			std::string preparedInputId_;
			std::uint64_t generation_ = 0;
			std::uint64_t activeRenderLeases_ = 0;
			std::uint64_t majorantGeneration_ = 0;
			std::uint64_t emissionCDFGeneration_ = 0;
			using ReversibleInstaller = std::function<bool(const FireSequencePreparedFrame&,std::function<void()>*)>;
			ReversibleInstaller frameInstaller_;
			std::string frameInstallerIdentity_;
			std::string activeBindingIdentity_;

			void ReleaseLease();
		public:
			explicit FireSequencePreparationController(
				const FireSequenceManifest& manifest ) : manifest_(&manifest) {}
			//! Binds the medium frame installer (must be called once before first prepare,
			//! with a 64-hex SHA-256 installerIdentity; rejects while any RenderLease is active).
			bool SetFrameInstaller(
				const std::function<bool(const FireSequencePreparedFrame&)>& installer,
				const std::string& installerIdentity,
				std::string& error );
			bool SetReversibleFrameInstaller(const ReversibleInstaller& installer,
				const std::string& installerIdentity, std::string& error);
			bool SetActiveBindingIdentity(
				const std::string& bindingIdentity,
				std::string& error );
			//! Idempotently prepares the immutable frame for `support` (no-op if prepared-input
			//! SHA-256 is unchanged). Fails with "mutation_frozen" if any RenderLease is active;
			//! populates `rollback` when provided so callers can undo medium + generation state.
			bool PrepareMediaForRender(
				const FireSequenceRenderTimeSupport& support,
				bool effectiveVelocityBlur,
				std::string& error, std::function<void()>* rollback = nullptr );
			//! Acquires an RAII lease pinning the current prepared frame/generation; fails if unprepared.
			RenderLease AcquireRenderLease( std::string& error );
			std::shared_ptr<const FireSequencePreparedFrame> PreparedFrame() const;
			std::string PreparedInputId() const;
			std::uint64_t Generation() const;
			std::uint64_t MajorantGeneration() const;
			std::uint64_t EmissionCDFGeneration() const;
			bool HasActiveRenderLease() const;
		};
	}
}

#endif
