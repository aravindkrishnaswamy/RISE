//////////////////////////////////////////////////////////////////////
//
//  FireSimulationRecords.h - Phase-C open physical-property record subsets
//
//  Canonical CBOR64-backed physical-property records for fire simulation:
//  methane fuel/thermochemistry and certified §3.7 constraint nullspaces
//  (FireSimulationMethaneRecord), multi-species NASA-9 thermochemistry
//  (FireSimulationThermochemistryRecord), molecular/LES transport closure
//  (FireSimulationTransportRecord), optically thin HITEMP CO2/H2O
//  Planck-mean opacity (FireSimulationGasOpacityRecord), and RED fixtures.
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#ifndef FIRESIMULATIONRECORDS_
#define FIRESIMULATIONRECORDS_

#include "FireOptics.h"
#include "RISECBOR64.h"
#include "FireFastMode.h"
#include <string>
#include <utility>
#include <vector>

namespace RISE
{
	//! Floating-point precision of the solver that produced a conservative
	//! state, selecting kappaEpsilon64 vs. kappaEpsilon32 in r60 admissibility.
	enum class FireStateProducerPrecision : unsigned char
	{
		Unknown=0u,
		Binary64=1u,
		Binary32=2u
	};

	//! One NASA-9 cp/R polynomial temperature segment [temperatureMinK, temperatureMaxK] (K).
	//! coefficients[0..6] hold a0..a6 for T^-2..T^4; sensibleEnthalpyOffsetJPerKG ensures
	//! C0 continuity and h_s(T_ref) = 0; certifiedCpLowerJPerKGK bounds cp from below (J/(kg*K)).
	struct FireThermochemistrySegment
	{
		double temperatureMinK;
		double temperatureMaxK;
		double coefficients[7];
		double sensibleEnthalpyOffsetJPerKG;
		double certifiedCpLowerJPerKGK;
	};

	//! Thermochemical species entry: molecular weight (kg/kmol), formation enthalpy
	//! at 298.15 K (J/kmol), and contiguous NASA-9 temperature segments.
	struct FireThermochemistrySpecies
	{
		std::string id;
		double molecularWeightKGPerKMol;
		double formationEnthalpyJPerKMol;
		std::vector<FireThermochemistrySegment> segments;
	};

	//! Certified linear constraint matrix A (constraintRows x stateDimension) and
	//! orthonormal nullspace basis N (stateDimension x nullity, row-major), verified
	//! in exact rationals at load time. Project() computes N * (N^T * input).
	struct FireCertifiedNullspace
	{
		std::vector<std::string> stateOrder;
		std::vector<std::string> constraintRowOrder;
		std::size_t constraintRows;
		std::size_t stateDimension;
		std::size_t declaredRank;
		std::size_t nullity;
		std::vector<double> constraintMatrix;
		std::vector<double> orthonormalBasis;

		FireCertifiedNullspace() : constraintRows(0), stateDimension(0),
			declaredRank(0), nullity(0) {}

		bool Project(
			const std::vector<double>& input,
			std::vector<double>& output,
			std::string* error = 0
			) const;
		//! Allocation-free projection for fixed-size solver face tuples.
		bool Project(
			const double* input,
			std::size_t inputCount,
			double* output,
			std::size_t outputCount,
			std::string* error = 0
			) const;
	};

	//! Roundoff budget factors (in units of machine epsilon for binary64/binary32)
	//! defining the single r60 accepted-state feasibility envelope (kappa * eps * scale).
	struct FireAcceptedStateFeasibilityEnvelope
	{
		double limiterOutwardFactorEpsilon64;
		double rowAccumulationFactorEpsilon64;
		double nullspaceProjectionFactorEpsilon64;
		double sourcePacketFactorEpsilon64;
		double ledgerReductionFactorEpsilon64;
		double derivedUnionFactorEpsilon64;
		double kappaEpsilon64;
		double remapFactorEpsilon32;
		double composedForceFactorEpsilon32;
		double projectionFactorEpsilon32;
		double sourcePacketFactorEpsilon32;
		double derivedUnionFactorEpsilon32;
		double kappaEpsilon32;

		FireAcceptedStateFeasibilityEnvelope() :
			limiterOutwardFactorEpsilon64(0.0), rowAccumulationFactorEpsilon64(0.0),
			nullspaceProjectionFactorEpsilon64(0.0), sourcePacketFactorEpsilon64(0.0),
			ledgerReductionFactorEpsilon64(0.0), derivedUnionFactorEpsilon64(0.0),
			kappaEpsilon64(0.0),remapFactorEpsilon32(0.0),
			composedForceFactorEpsilon32(0.0),projectionFactorEpsilon32(0.0),
			sourcePacketFactorEpsilon32(0.0),
			derivedUnionFactorEpsilon32(0.0),kappaEpsilon32(0.0) {}
	};

	//! Phase 3 V2 explicit admissibility rows (Appendix A §4.1.1): each row r
	//! asserts dot(row_r, Q) <= 0 over the 11-component V2 tuple
	//! Q = [rho_tot*Z_f, rho_tot*Z_w, FUEL, O2, N2, CO2, H2O, CO, C(gr), H2O(l), H_s].
	//! Rows 0..10 are exact rationals rounded to binary64 (fuel, total water,
	//! carrier, eight constituents); rows 11..12 carry the binary64 lower/upper
	//! sensible-enthalpy bounds h_k(250 K) and h_k(5000 K).
	struct FireAdmissibilityBoundsV2
	{
		static constexpr std::size_t RowCount = 13u;
		static constexpr std::size_t ColumnCount = 11u;
		static constexpr std::size_t MassRowCount = 11u;
		std::vector<std::string> stateOrder;
		std::vector<std::string> rowNames;
		//! Row-major RowCount x ColumnCount.
		std::vector<double> coefficients;
		//! max(1, nuH2OMass): the fuel weight of the shared V2 mass-block scale.
		double massBlockFuelScale;

		FireAdmissibilityBoundsV2() : massBlockFuelScale(0.0) {}
	};

	//! Which record schema a loader admits.  V1 is the default everywhere, so the
	//! existing V1 readers never accept a Phase 3 V2 record; V2 readers ask for
	//! V2, and a reader that binds either (schema-3 V2 caches) asks for Any.
	enum class FireRecordSchema : unsigned char
	{
		V1=1u,
		V2=2u,
		Any=0u
	};

	//! Canonical synthetic RED inputs.  These records are deliberately not
	//! loadable as physical fuel presets.
	struct FireSimulationSolverFixtureRecords
	{
		static const RISECBOR64::Bytes& NearRankDeficientV1();
		static const RISECBOR64::Bytes& CorrectRankWrongSubspaceV1();
		//! Runs a pinned synthetic candidate through the same §3.7 validator
		//! used by the physical record and succeeds only when that validator
		//! rejects the deliberately false certificate for the intended reason.
		static bool RejectsCandidateCertificate(
			const RISECBOR64::Bytes& bytes,
			std::string* error = 0
			);
	};

	//! Complete r51 methane substrate.  Unlike OpenSubsetV1 this record owns
	//! the physical species/order, element/reaction arithmetic and both §3.7
	//! certified nullspaces; wax/wood owner-gated stubs are not members.
	class FireSimulationMethaneRecord
	{
		bool m_valid;
		std::string m_fuelId;
		std::string m_recordName;
		std::string m_recordId;
		RISECBOR64::Bytes m_recordBytes;
		double m_temperatureMinK;
		double m_temperatureMaxK;
		double m_referenceTemperatureK;
		double m_injectedTemperatureK;
		double m_pressurePa;
		double m_lowerHeatingValueJPerKG;
		double m_stoichiometricOxygenKGPerKGFuel;
		double m_sootOxygenKGPerKGCarbon;
		double m_sootCO2KGPerKGCarbon;
		double m_sootHeatReleaseJPerKGCarbon;
		double m_pilotTemperatureK;
		double m_autoignitionTemperatureK;
		double m_sootOxidationTemperatureK;
		double m_sootYieldKGPerKGFuel;
		double m_defaultSootLspPrefactorM3PerKGS;
		double m_defaultSootLtbDiameterNM;
		double m_defaultRadiativeFraction;
		double m_radiativeFractionMinimum;
		double m_radiativeFractionMaximum;
		std::string m_sootDensityOpticsRecordName;
		std::string m_sootDensityOpticsRecordId;
		std::vector<FireThermochemistrySpecies> m_thermochemistrySpecies;
		std::vector<std::string> m_speciesOrder;
		std::vector<std::string> m_elementOrder;
		std::vector<double> m_elementMassFractionMatrix;
		std::vector<double> m_ambientMassFractions;
		std::vector<double> m_injectedMassFractions;
		std::vector<double> m_primaryReactionDelta;
		std::vector<double> m_sootOxidationDelta;
		FireCertifiedNullspace m_reconstruction;
		FireCertifiedNullspace m_nonadvectiveFluxProjection;
		FireAcceptedStateFeasibilityEnvelope m_acceptedStateFeasibilityEnvelope;
		std::vector<std::string> m_predictiveBlockers;
		// Phase 3 (schema_version 2) members; V1 records leave the V2-only ones empty.
		unsigned int m_schemaVersion;
		double m_waterProductMassPerFuelMass;
		double m_liquidWaterLatentHeatReferenceJPerKG;
		double m_transportLookupMinK, m_transportLookupMaxK;
		double m_opacityLookupMinK, m_opacityLookupMaxK;
		FireAdmissibilityBoundsV2 m_admissibilityBoundsV2;

		bool LoadSemanticRecord(
			const RISECBOR64::Value& record,
			std::string* error
			);

	public:
		static constexpr double DefaultMethaneSootLspPrefactorM3PerKGS = 0.68;
		static constexpr double DefaultMethaneSootLtbDiameterNM = 20.0;

		FireSimulationMethaneRecord();

		//! Decodes and verifies canonical CBOR64 bytes against the pinned adopted
		//! methane preset SHA-256, exact stoichiometry, and §3.7 nullspace proofs.
		//! Admits only the requested schema (default V1: a V2 record is refused).
		bool LoadCanonicalRecord(
			const RISECBOR64::Bytes& bytes,
			std::string* error = 0,
			FireRecordSchema schema = FireRecordSchema::V1
			);
		//! Test hook: the full semantic validation of a decoded record (no identity
		//! pin), so a mutated field reaches the check that owns it.  Refuses a record
		//! whose schema_version is not `schema`.
		static bool ValidateSemanticRecordForTest(
			const RISECBOR64::Value& record,
			FireRecordSchema schema,
			std::string* error = 0
			);

		//! Built-in embedded methane record (preview_only; verified against pinned SHA-256).
		static const FireSimulationMethaneRecord& PhysicalV1();
		//! Built-in embedded propane (C3H8) record (preview_only; verified against pinned SHA-256).
		static const FireSimulationMethaneRecord& PhysicalPropaneV1();
		//! Built-in embedded dry flaming wood volatiles surrogate (WOOD_VOL) record (preview_only; verified against pinned SHA-256).
		static const FireSimulationMethaneRecord& PhysicalWoodV1();
		//! Resolves a built-in physical fuel record by fuel id ("methane", "propane", or "wood";
		//! empty defaults to methane); returns nullptr on unknown fuel ids.
		static const FireSimulationMethaneRecord* FindPhysicalFuelById( const std::string& fuelId );
		//! Resolves a built-in physical fuel record by its canonical 64-hex SHA-256 record ID
		//! (empty defaults to methane for backwards compatibility); returns nullptr if unknown.
		static const FireSimulationMethaneRecord* FindPhysicalFuelByRecordId( const std::string& recordId );
		//! Phase 3 embedded V2 records (schema_version 2, 2.0.0-preview.1, preview_only):
		//! the 8-species order [FUEL, O2, N2, CO2, H2O, CO, C(gr), H2O(l)] on [250, 5000] K.
		static const FireSimulationMethaneRecord& PhysicalMethaneV2();
		static const FireSimulationMethaneRecord& PhysicalPropaneV2();
		static const FireSimulationMethaneRecord& PhysicalWoodV2();
		//! V2 record by fuel id ("methane", "propane", "wood"; empty = methane); nullptr if unknown.
		static const FireSimulationMethaneRecord* FindPhysicalFuelV2ById( const std::string& fuelId );
		//! V2 record by canonical SHA-256 record ID; nullptr if unknown (no empty default).
		static const FireSimulationMethaneRecord* FindPhysicalFuelV2ByRecordId( const std::string& recordId );

		bool IsValid() const { return m_valid; }
		//! 1 for the byte-frozen V1 records, 2 for the Phase 3 V2 records (0 when invalid).
		unsigned int SchemaVersion() const { return m_valid ? m_schemaVersion : 0u; }
		//! nu_H2O,mass: kg of H2O produced per kg of fuel by the primary reaction
		//! (exact record rational rounded to binary64; defined for V1 and V2).
		double WaterProductMassPerFuelMass() const { return m_waterProductMassPerFuelMass; }
		//! V2 only: the 13 explicit admissibility rows (empty for V1 records).
		const FireAdmissibilityBoundsV2& AdmissibilityBoundsV2() const
		{
			return m_admissibilityBoundsV2;
		}
		//! V2 only: dot(row_r, Q) for the 13 rows over an 11-component V2 tuple.
		bool AdmissibilityRowValuesV2(
			const double* conservativeValues, std::size_t count,
			double* rowValues, std::size_t rowCount,
			std::string* error = 0 ) const;
		//! V2 only: L_v(T_ref = 300 K) of H2O(l) (J/kg; 0 for V1 records).
		double LiquidWaterLatentHeatReferenceJPerKG() const
		{
			return m_liquidWaterLatentHeatReferenceJPerKG;
		}
		//! V2 only: L_v(T) = L_v(T_ref) + h_s,H2O(T) - h_s,H2O(l)(T) (J/kg) on the record domain.
		bool LatentHeatOfVaporizationJPerKG(
			double temperatureK, double& result, std::string* error = 0 ) const;
		//! Lookup subdomains (V2: transport [250, 3000] K, HITEMP opacity [300, 2500] K,
		//! clamped for lookup only; V1: transport [300, 3000] K, opacity [300, 2500] K).
		double TransportLookupTemperatureMinK() const { return m_transportLookupMinK; }
		double TransportLookupTemperatureMaxK() const { return m_transportLookupMaxK; }
		double OpacityLookupTemperatureMinK() const { return m_opacityLookupMinK; }
		double OpacityLookupTemperatureMaxK() const { return m_opacityLookupMaxK; }
		bool IsPredictiveQualified() const
		{
			return m_valid && m_predictiveBlockers.empty();
		}
		const std::string& FuelId() const { return m_fuelId; }
		const std::string& FuelSpeciesName() const
		{
			static const std::string empty;
			return m_speciesOrder.empty() ? empty : m_speciesOrder[0];
		}
		const std::string& RecordName() const { return m_recordName; }
		const std::string& RecordId() const { return m_recordId; }
		const RISECBOR64::Bytes& RecordBytes() const { return m_recordBytes; }
		double TemperatureMinK() const { return m_temperatureMinK; }
		double TemperatureMaxK() const { return m_temperatureMaxK; }
		double ReferenceTemperatureK() const { return m_referenceTemperatureK; }
		double InjectedTemperatureK() const { return m_injectedTemperatureK; }
		double ThermodynamicPressurePa() const { return m_pressurePa; }
		double LowerHeatingValueJPerKG() const { return m_lowerHeatingValueJPerKG; }
		double StoichiometricOxygenKGPerKGFuel() const
		{
			return m_stoichiometricOxygenKGPerKGFuel;
		}
		double SootOxygenKGPerKGCarbon() const { return m_sootOxygenKGPerKGCarbon; }
		double SootCO2KGPerKGCarbon() const { return m_sootCO2KGPerKGCarbon; }
		double SootHeatReleaseJPerKGCarbon() const
		{
			return m_sootHeatReleaseJPerKGCarbon;
		}
		double PilotTemperatureK() const { return m_pilotTemperatureK; }
		double AutoignitionTemperatureK() const { return m_autoignitionTemperatureK; }
		double SootOxidationTemperatureK() const { return m_sootOxidationTemperatureK; }
		double SootYieldKGPerKGFuel() const { return m_sootYieldKGPerKGFuel; }
		//! Calibrated LSP rich-window prefactor A_f (m^3/(kg*s)) and primary spherule
		//! diameter d_p (nm) for the fire.methane v5 soot closure (docs/FIRE_SMOKE_SOOT_LSP_ANALYSIS.md).
		double DefaultSootLspPrefactorM3PerKGS() const { return m_defaultSootLspPrefactorM3PerKGS; }
		double DefaultSootLtbDiameterNM() const { return m_defaultSootLtbDiameterNM; }
		//! Reaction heat (J/kg C) of the O2-free nullspace formation vector (s_C/s_st)*primary - sootOx.
		//! Must be non-negative so gasHeatReleaseWPerM3 stays non-negative for every fuel record.
		double SootLspFormationHeatJPerKGCarbon() const
		{
			if( !(m_stoichiometricOxygenKGPerKGFuel > 0.0) ) return -1.0;
			return (m_sootOxygenKGPerKGCarbon / m_stoichiometricOxygenKGPerKGFuel) *
				m_lowerHeatingValueJPerKG - m_sootHeatReleaseJPerKGCarbon;
		}
		double DefaultRadiativeFraction() const { return m_defaultRadiativeFraction; }
		//! Returns default chi_r unless hasCaseOverride is set with a valid 64-hex
		//! caseRecordId and caseOverride in [0, 1].
		bool ResolveRadiativeFraction(
			const char* caseRecordId,
			bool hasCaseOverride,
			double caseOverride,
			double& result,
			std::string* error = 0
			) const;
		//! Resolves soot density (kg/m^3) from the adopted predictive FireOpticsPreset
		//! matching this record's pinned optics name and SHA-256 ID; rejects synthetic presets.
		bool ResolveSootDensityKGPerM3(
			const FireOpticsPreset& optics,
			double& result,
			std::string* error = 0
			) const;
		const std::vector<std::string>& SpeciesOrder() const { return m_speciesOrder; }
		const FireThermochemistrySpecies* FindSpecies( const char* id ) const;
		//! NASA-9 cp (J/(kg*K)) and sensible enthalpy h_s (J/kg, zero at ReferenceTemperatureK());
		//! all temperature queries reject strictly outside the species' certified domain.
		bool CpJPerKGK( const char* speciesId, double temperatureK,
			double& result, std::string* error = 0 ) const;
		//! Evaluates cp for the complete record order without name lookups or allocation.
		bool CpBySpeciesOrderJPerKGK(
			double temperatureK, double* result, std::size_t count,
			std::string* error = 0 ) const;
		bool SensibleEnthalpyJPerKG( const char* speciesId, double temperatureK,
			double& result, std::string* error = 0 ) const;
		//! Allocation-free species lookup in the record's exact SpeciesOrder().
		bool SensibleEnthalpyBySpeciesOrderJPerKG(
			std::size_t speciesIndex,
			double temperatureK,
			double& result,
			std::string* error = 0
			) const;
		//! Evaluates the complete record order with shared temperature powers.
		bool SensibleEnthalpiesBySpeciesOrderJPerKG(
			double temperatureK,
			double* result,
			std::size_t count,
			std::string* error = 0
			) const;
		bool MixtureSensibleEnergyJPerM3(
			const std::vector<std::pair<std::string,double> >& massDensitiesKGPerM3,
			double temperatureK, double& result, std::string* error = 0 ) const;
		//! Allocation-free equivalent for solver cells in the record's exact SpeciesOrder().
		bool MixtureSensibleEnergyBySpeciesOrderJPerM3(
			const double* massDensitiesKGPerM3, std::size_t count,
			double temperatureK, double& result, std::string* error = 0 ) const;
		bool InvertMixtureTemperatureK(
			const std::vector<std::pair<std::string,double> >& massDensitiesKGPerM3,
			double sensibleEnergyJPerM3, double& result, std::string* error = 0 ) const;
		//! Allocation-free equivalent for solver cells in the record's exact SpeciesOrder().
		bool InvertMixtureTemperatureBySpeciesOrderK(
			const double* massDensitiesKGPerM3, std::size_t count,
			double sensibleEnergyJPerM3, double& result, std::string* error = 0 ) const;
		//! The single r60 accepted-state predicate over the production component
		//! order [rhoTotalZ, seven species, sensible energy].
		bool AcceptedConservativeStateAdmissibleByComponentOrder(
			const double* conservativeValues, std::size_t count,
			const double* lowerSensibleEnthalpyJPerKG,
			const double* upperSensibleEnthalpyJPerKG,
			std::size_t enthalpyCount,
			FireStateProducerPrecision producerPrecision,
			std::string* error = 0 ) const;
		//! Canonical allocation-free accepted-state inversion over explicit bounds.
		//! Signed stored constituent densities define sensible energy; positive-part
		//! gas availability defines the ideal-gas pressure ratio p/P0.
		bool InvertAcceptedConservativeStateByComponentOrder(
			const double* conservativeValues, std::size_t count,
			double lowerTemperatureK, double upperTemperatureK,
			FireStateProducerPrecision producerPrecision,
			double& temperatureK, double& pressureRatio,
			std::string* error = 0 ) const;
		//! Canonical accepted-state ideal-gas evaluation at a represented
		//! temperature. This preserves the oracle's gas-density, molar-density,
		//! mean-weight, represented-pressure operation order.
		bool AcceptedConservativePressureRatioAtTemperatureByComponentOrder(
			const double* conservativeValues, std::size_t count,
			double temperatureK, FireStateProducerPrecision producerPrecision,
			double& pressureRatio, std::string* error = 0 ) const;
		//! Accepted-state EOS volume ratio used by the resident manifold gate.
		//! This first executes the single r60 predicate above; signed stored
		//! densities participate in energy inversion and positive-part gas
		//! availability participates in the ideal-gas volume.
		bool AcceptedConservativeVolumeRatioByComponentOrder(
			const double* conservativeValues, std::size_t count,
			FireStateProducerPrecision producerPrecision,
			double& result, std::string* error = 0 ) const;
		//! Exact tangent of the accepted-state EOS volume ratio in the
		//! record's conservative component order. The supplied rate is a
		//! physical per-second rate, not a finite source increment.
		bool DivergenceFromDiscreteRateByComponentOrder(
			const double* conservativeValues, std::size_t conservativeCount,
			const double* rateValuesPerS, std::size_t rateCount,
			double temperatureK, FireStateProducerPrecision producerPrecision,
			double& result, std::string* error = 0 ) const;
		const std::vector<std::string>& ElementOrder() const { return m_elementOrder; }
		const std::vector<double>& ElementMassFractionMatrix() const
		{
			return m_elementMassFractionMatrix;
		}
		const std::vector<double>& AmbientMassFractions() const
		{
			return m_ambientMassFractions;
		}
		const std::vector<double>& InjectedMassFractions() const
		{
			return m_injectedMassFractions;
		}
		const std::vector<double>& PrimaryReactionDelta() const
		{
			return m_primaryReactionDelta;
		}
		const std::vector<double>& SootOxidationDelta() const
		{
			return m_sootOxidationDelta;
		}
		const FireCertifiedNullspace& ConservativeReconstruction() const
		{
			return m_reconstruction;
		}
		const FireCertifiedNullspace& NonadvectiveFluxProjection() const
		{
			return m_nonadvectiveFluxProjection;
		}
		const FireAcceptedStateFeasibilityEnvelope& AcceptedStateFeasibilityEnvelope() const
		{
			return m_acceptedStateFeasibilityEnvelope;
		}
		const std::vector<std::string>& PredictiveBlockers() const
		{
			return m_predictiveBlockers;
		}
	};

	//! Open multi-species NASA-9 thermochemistry subset (preview_only; carries
	//! measured condensed-organics cp, pentacosane CH2-increment certificate, and
	//! owner-gated missing-record stubs). Rejects out-of-domain temperature queries.
	class FireSimulationThermochemistryRecord
	{
		bool m_valid;
		std::string m_recordName;
		std::string m_recordId;
		RISECBOR64::Bytes m_recordBytes;
		double m_temperatureMinK;
		double m_temperatureMaxK;
		double m_referenceTemperatureK;
		std::vector<FireThermochemistrySpecies> m_species;
		std::vector<std::string> m_predictiveBlockers;

		bool LoadSemanticRecord(
			const RISECBOR64::Value& record,
			std::string* error
			);

	public:
		FireSimulationThermochemistryRecord();

		bool LoadCanonicalRecord(
			const RISECBOR64::Bytes& bytes,
			std::string* error = 0
			);

		static const FireSimulationThermochemistryRecord& OpenSubsetV1();

		bool IsValid() const { return m_valid; }
		bool IsPredictiveQualified() const
		{
			return m_valid && m_predictiveBlockers.empty();
		}
		const std::string& RecordName() const { return m_recordName; }
		const std::string& RecordId() const { return m_recordId; }
		const RISECBOR64::Bytes& RecordBytes() const { return m_recordBytes; }
		const std::vector<std::string>& PredictiveBlockers() const
		{
			return m_predictiveBlockers;
		}
		double TemperatureMinK() const { return m_temperatureMinK; }
		double TemperatureMaxK() const { return m_temperatureMaxK; }
		double ReferenceTemperatureK() const { return m_referenceTemperatureK; }

		const FireThermochemistrySpecies* FindSpecies( const char* id ) const;
		bool CpJPerKGK(
			const char* speciesId,
			double temperatureK,
			double& result,
			std::string* error = 0
			) const;
		bool SensibleEnthalpyJPerKG(
			const char* speciesId,
			double temperatureK,
			double& result,
			std::string* error = 0
			) const;
		bool MixtureSensibleEnergyJPerM3(
			const std::vector<std::pair<std::string,double> >& massDensitiesKGPerM3,
			double temperatureK,
			double& result,
			std::string* error = 0
			) const;
		bool InvertMixtureTemperatureK(
			const std::vector<std::pair<std::string,double> >& massDensitiesKGPerM3,
			double sensibleEnergyJPerM3,
			double& result,
			std::string* error = 0
			) const;
	};

	//! Phase 3 V2 phase-split thermochemistry record (schema_version 2): the gas
	//! ("fire_sim_gas_thermochemistry_v2") or aerosol ("fire_sim_aerosol_thermochemistry_v2",
	//! C(gr) and H2O(l)) subset of a V2 fuel record on [250, 5000] K.  The embedded
	//! records are cross-checked species by species against their V2 fuel record.
	class FireSimulationPhaseThermochemistryRecordV2
	{
	public:
		enum class Phase : unsigned char { Invalid=0u, Gas=1u, Aerosol=2u };

		FireSimulationPhaseThermochemistryRecordV2();

		bool LoadCanonicalRecord(
			const RISECBOR64::Bytes& bytes,
			std::string* error = 0
			);
		//! Test hook: the semantic validation of a decoded record without the identity pin.
		static bool ValidateSemanticRecordForTest(
			const RISECBOR64::Value& record,
			std::string* error = 0
			);

		//! Embedded gas/aerosol records for "methane", "propane" or "wood"
		//! (empty = methane); an invalid record for an unknown fuel.
		static const FireSimulationPhaseThermochemistryRecordV2& GasV2( const std::string& fuelId );
		static const FireSimulationPhaseThermochemistryRecordV2& AerosolV2( const std::string& fuelId );

		bool IsValid() const { return m_valid; }
		Phase RecordPhase() const { return m_phase; }
		const std::string& RecordName() const { return m_recordName; }
		const std::string& RecordId() const { return m_recordId; }
		const RISECBOR64::Bytes& RecordBytes() const { return m_recordBytes; }
		const std::string& SourceSnapshotSHA256() const { return m_sourceSnapshot; }
		double TemperatureMinK() const { return m_temperatureMinK; }
		double TemperatureMaxK() const { return m_temperatureMaxK; }
		const std::vector<FireThermochemistrySpecies>& Species() const { return m_species; }
		const FireThermochemistrySpecies* FindSpecies( const char* id ) const;

	private:
		bool m_valid;
		Phase m_phase;
		std::string m_recordName;
		std::string m_recordId;
		std::string m_sourceSnapshot;
		RISECBOR64::Bytes m_recordBytes;
		double m_temperatureMinK;
		double m_temperatureMaxK;
		std::vector<FireThermochemistrySpecies> m_species;

		bool LoadSemanticRecord(
			const RISECBOR64::Value& record,
			std::string* error
			);
	};

	//! Per-species temperature-indexed PCHIP curves for dynamic viscosity (Pa*s)
	//! and thermal conductivity (W/(m*K)), reusing DifferentiableSpectrum over K.
	struct FireTransportSpecies
	{
		std::string id;
		DifferentiableSpectrum viscosity;
		DifferentiableSpectrum conductivity;
	};

	//! Molecular and LES subgrid transport closure record (preview_only): per-species
	//! PCHIP viscosity/conductivity tables, Wilke viscosity and Wassiljewa-Mason-Saxena
	//! conductivity mixing laws, Vreman eddy viscosity, and effective transport coupling.
	class FireSimulationTransportRecord
	{
		bool m_valid;
		std::string m_recordName;
		std::string m_recordId;
		RISECBOR64::Bytes m_recordBytes;
		double m_temperatureMinK;
		double m_temperatureMaxK;
		double m_turbulentPrandtl;
		double m_turbulentSchmidt;
		double m_vremanCv;
		double m_vremanCnu;
		double m_chemicalTimeS;
		double m_criticalFlameTemperatureK;
		std::vector<FireTransportSpecies> m_species;
		std::vector<std::string> m_predictiveBlockers;
		// Phase 3 (schema_version 2): lookups clamp to [m_temperatureMinK,
		// m_temperatureMaxK] for state temperatures inside the state domain.
		unsigned int m_schemaVersion;
		double m_stateTemperatureMinK;
		double m_stateTemperatureMaxK;
		std::string m_lowTemperatureSidecarSHA256;

		bool LoadSemanticRecord(
			const RISECBOR64::Value& record,
			std::string* error
			);
		//! V1: the temperature unchanged (out-of-domain lookups are rejected).
		//! V2: clamped into the transport domain when inside the state domain.
		double LookupTemperatureK( double temperatureK ) const
		{
			if( m_schemaVersion < 2u || !(temperatureK >= m_stateTemperatureMinK) ||
				!(temperatureK <= m_stateTemperatureMaxK) ) return temperatureK;
			return temperatureK > m_temperatureMaxK ? m_temperatureMaxK :
				(temperatureK < m_temperatureMinK ? m_temperatureMinK : temperatureK);
		}

	public:
		FireSimulationTransportRecord();

		//! Admits only the requested schema (default V1: a V2 record is refused).
		bool LoadCanonicalRecord(
			const RISECBOR64::Bytes& bytes,
			std::string* error = 0,
			FireRecordSchema schema = FireRecordSchema::V1
			);

		static const FireSimulationTransportRecord& OpenV1();
		static const FireSimulationTransportRecord& OpenPropaneV1();
		static const FireSimulationTransportRecord& OpenWoodV1();
		//! Phase 3 V2 transport (schema_version 2): 111 knots on [250, 3000] K, lookups
		//! clamped above 3000 K up to the [250, 5000] K state domain.
		static const FireSimulationTransportRecord& OpenMethaneV2();
		static const FireSimulationTransportRecord& OpenPropaneV2();
		static const FireSimulationTransportRecord& OpenWoodV2();
		//! Returns the transport record matching the given fuel (OpenV1 for methane, OpenPropaneV1 for propane, OpenWoodV1 for wood;
		//! the Open*V2 record of the same fuel for a schema_version 2 fuel record).
		static const FireSimulationTransportRecord& ForFuel( const FireSimulationMethaneRecord& fuel );

		bool IsValid() const { return m_valid; }
		//! 1 for V1 records, 2 for V2 (0 when invalid).
		unsigned int SchemaVersion() const { return m_valid ? m_schemaVersion : 0u; }
		//! V2: the state temperature domain [250, 5000] K inside which lookups clamp.
		double StateTemperatureMinK() const { return m_stateTemperatureMinK; }
		double StateTemperatureMaxK() const { return m_stateTemperatureMaxK; }
		//! V2: SHA-256 of the canonical low-temperature Cantera sidecar.
		const std::string& LowTemperatureSidecarSHA256() const { return m_lowTemperatureSidecarSHA256; }
		//! Number of tabulated temperature knots (identical for every species).
		std::size_t TemperatureKnotCount() const
		{
			return m_species.empty() ? 0u : m_species.front().viscosity.Wavelengths().size();
		}
		bool IsPredictiveQualified() const
		{
			return m_valid && m_predictiveBlockers.empty();
		}
		const std::string& RecordName() const { return m_recordName; }
		const std::string& RecordId() const { return m_recordId; }
		const RISECBOR64::Bytes& RecordBytes() const { return m_recordBytes; }
		const std::vector<std::string>& PredictiveBlockers() const
		{
			return m_predictiveBlockers;
		}
		double TemperatureMinK() const { return m_temperatureMinK; }
		double TemperatureMaxK() const { return m_temperatureMaxK; }
		double TurbulentPrandtl() const { return m_turbulentPrandtl; }
		double TurbulentSchmidt() const { return m_turbulentSchmidt; }
		double VremanCv() const { return m_vremanCv; }
		double VremanCnu() const { return m_vremanCnu; }
		double ChemicalTimeS() const { return m_chemicalTimeS; }
		double CriticalFlameTemperatureK() const
		{
			return m_criticalFlameTemperatureK;
		}

		const FireTransportSpecies* FindSpecies( const char* id ) const;
		//! Pure-species viscosity (Pa*s) and thermal conductivity (W/(m*K)); rejects out-of-domain K.
		bool ViscosityPaS(
			const char* speciesId,
			double temperatureK,
			double& result,
			std::string* error = 0
			) const;
		bool ConductivityWPerMK(
			const char* speciesId,
			double temperatureK,
			double& result,
			std::string* error = 0
			) const;
		//! Wilke mixture viscosity (Pa*s) and Wassiljewa-Mason-Saxena mixture conductivity (W/(m*K)).
		bool MixtureViscosityPaS(
			const std::vector<std::pair<std::string,double> >& massFractions,
			const FireSimulationThermochemistryRecord& thermochemistry,
			double temperatureK,
			double& result,
			std::string* error = 0
			) const;
		bool MixtureViscosityPaS(
			const std::vector<std::pair<std::string,double> >& massFractions,
			const FireSimulationMethaneRecord& thermochemistry,
			double temperatureK,
			double& result,
			std::string* error = 0
			) const;
		bool MixtureConductivityWPerMK(
			const std::vector<std::pair<std::string,double> >& massFractions,
			const FireSimulationThermochemistryRecord& thermochemistry,
			double temperatureK,
			double& result,
			std::string* error = 0
			) const;
		bool MixtureConductivityWPerMK(
			const std::vector<std::pair<std::string,double> >& massFractions,
			const FireSimulationMethaneRecord& thermochemistry,
			double temperatureK,
			double& result,
			std::string* error = 0
			) const;
		//! Allocation-free Wilke/WMS evaluation in the methane record's species order.
		bool MixturePropertiesBySpeciesOrder(
			const double* massFractions, std::size_t count,
			const FireSimulationMethaneRecord& thermochemistry,
			double temperatureK, double& viscosityPaS,
			double& conductivityWPerMK, std::string* error = 0
			) const;
		//! Anisotropic Vreman SGS eddy viscosity (m^2/s) from alpha_ij = du_j/dx_i (1/s)
		//! and directional MAC filter widths Delta_m (m); returns 0 when ||alpha||_F = 0.
		bool VremanEddyViscosityM2PerS(
			const double velocityGradientPerS[3][3],
			const double directionalWidthsM[3],
			double& result,
			std::string* error = 0
			) const;
		//! Combines molecular and SGS transport (zeroing SGS terms when dns is true):
		//! D_mol = k_mol/(rho*cp), D_sgs = nu_sgs/Sc_t, mu_eff = mu_mol + rho*nu_sgs,
		//! k_eff = k_mol + rho*cp*nu_sgs/Pr_t.
		bool EffectiveTransport(
			double molecularViscosityPaS,
			double molecularConductivityWPerMK,
			double gasDensityKGPerM3,
			double gasCpJPerKGK,
			double eddyViscosityM2PerS,
			bool dns,
			double& molecularDiffusivityM2PerS,
			double& sgsDiffusivityM2PerS,
			double& totalDiffusivityM2PerS,
			double& effectiveViscosityPaS,
			double& effectiveConductivityWPerMK,
			std::string* error = 0
			) const;
	};

	//! One 50 K x 50 K cell of the C1 bicubic-Hermite Planck-mean cross-section surface
	//! in local normalized coordinates (u, v) in [0, 1]^2, with certified partial-derivative bounds.
	struct FireGasOpacityCell
	{
		double coefficients[4][4];
		double gasDerivativeMinimum;
		double gasDerivativeMaximum;
		double radiationDerivativeMinimum;
		double radiationDerivativeMaximum;
	};

	//! Tabulated HITEMP species ("H2O" or "CO2") on a 45 x 45 [300, 2500] K lattice
	//! (50 K spacing) yielding 44 x 44 row-major bicubic cells.
	struct FireGasOpacitySpecies
	{
		std::string id;
		std::vector<double> gasTemperatureAxisK;
		std::vector<double> radiationTemperatureAxisK;
		std::vector<FireGasOpacityCell> cells;
	};

	//! Certified simulator-only optically-thin CO2/H2O Planck means.
	class FireSimulationGasOpacityRecord
	{
		bool m_valid;
		std::string m_recordName;
		std::string m_recordId;
		RISECBOR64::Bytes m_recordBytes;
		double m_temperatureMinK;
		double m_temperatureMaxK;
		std::vector<FireGasOpacitySpecies> m_species;

		bool LoadSemanticRecord(
			const RISECBOR64::Value& record,
			std::string* error
			);

	public:
		FireSimulationGasOpacityRecord();

		bool LoadCanonicalRecord(
			const RISECBOR64::Bytes& bytes,
			std::string* error = 0
			);

		static const FireSimulationGasOpacityRecord& HITEMPPlanckMeanV1();

		bool IsValid() const { return m_valid; }
		const std::string& RecordName() const { return m_recordName; }
		const std::string& RecordId() const { return m_recordId; }
		const RISECBOR64::Bytes& RecordBytes() const { return m_recordBytes; }
		double TemperatureMinK() const { return m_temperatureMinK; }
		double TemperatureMaxK() const { return m_temperatureMaxK; }

		const FireGasOpacitySpecies* FindSpecies( const char* id ) const;

		//! Returns sigma_P and its two analytic partial derivatives.
		bool PlanckMeanCrossSectionM2PerMolecule(
			const char* speciesId,
			double gasTemperatureK,
			double radiationTemperatureK,
			double& result,
			double& gasTemperatureDerivative,
			double& radiationTemperatureDerivative,
			std::string* error = 0
			) const;

		//! Encloses both partial derivatives over a closed temperature rectangle.
		bool PlanckMeanDerivativeEnclosure(
			const char* speciesId,
			double gasTemperatureMinimumK,
			double gasTemperatureMaximumK,
			double radiationTemperatureMinimumK,
			double radiationTemperatureMaximumK,
			double& gasDerivativeMinimum,
			double& gasDerivativeMaximum,
			double& radiationDerivativeMinimum,
			double& radiationDerivativeMaximum,
			std::string* error = 0
			) const;
	};
}

#endif
