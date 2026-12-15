//////////////////////////////////////////////////////////////////////
//
//  FireSequence.cpp - Canonical Phase-C fire sequence contract
//
//  Implements canonical fire-sequence CBOR64 manifest validation,
//  deterministic OpenVDB UUID canonicalization, scene-to-simulation
//  time mapping, OpenVDB dense/native frame extraction, and
//  transactional frame preparation with render leases.
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "FireSequence.h"
#include "../Simulation/SimulationCache.h"
#include "../Simulation/SimulationGrid.h"
#include "FireCase.h"
#include "FireSimulationRecords.h"
#include "../Simulation/Fire/FireCondensableStream.h"
#include "../Rendering/FrameStore.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <set>
#include <sstream>

#if defined(RISE_ENABLE_OPENVDB)
#include "../Simulation/SimulationVDBGrid.h"
#include <openvdb/openvdb.h>
#include <openvdb/io/Stream.h>
#endif

namespace RISE
{
	namespace Implementation
	{
		namespace
		{
			using RISECBOR64::Value;

			// ------------------------------------------------------------------
			// CBOR schema helpers and embedded aerosol/chem record validators
			// ------------------------------------------------------------------
			bool Fail( std::string& error, const std::string& message )
			{
				error = message;
				return false;
			}

			bool ExactKeys( const Value& value, std::initializer_list<const char*> keys,
				std::initializer_list<const char*> optionalKeys={} )
			{
				if( value.GetType() != Value::Map ) return false;
				std::size_t expected=keys.size();
				for( const char* key : optionalKeys ) if( value.Find(key) ) ++expected;
				if( value.GetMap().size()!=expected ) return false;
				for( const char* key : keys ) if( !value.Find(key) ) return false;
				return true;
			}

			bool ReadFinite( const Value* value, double& result )
			{
				if( !value || value->GetType() != Value::Float64 ) return false;
				result = value->GetFloat();
				return std::isfinite(result);
			}

			bool ReadSigned( const Value* value, std::int64_t& result )
			{
				if( !value ) return false;
				if( value->GetType() == Value::UnsignedInteger ) {
					if( value->GetIntegerArgument() > static_cast<std::uint64_t>(
						std::numeric_limits<std::int64_t>::max()) ) return false;
					result = static_cast<std::int64_t>(value->GetIntegerArgument());
					return true;
				}
				if( value->GetType() != Value::NegativeInteger ||
					value->GetIntegerArgument() >= static_cast<std::uint64_t>(
						std::numeric_limits<std::int64_t>::max()) ) return false;
				result = -1-static_cast<std::int64_t>(value->GetIntegerArgument());
				return true;
			}

			bool IsDigest( const std::string& digest )
			{
				if( digest.size() != 64u ) return false;
				for( char c : digest ) if( !((c >= '0' && c <= '9') ||
					(c >= 'a' && c <= 'f')) ) return false;
				return true;
			}

			template<std::size_t N>
			bool ReadFloatArray( const Value* value, std::array<double,N>& output );

			// Validates the embedded fire-aerosol-thermochemistry-v1 record against
			// the sequence's fuel record (C(gr) solid phase, matching T_ref and domain).
			// Schema 3 (Appendix A §4.2 item 1): the optional "water_mist_phase", the
			// Eulerian re-condensed water H2O(l) carried by a V2 run, described like the
			// carbon phase.  Its fuel record must define H2O(l) (a V2 record); a V1 fuel
			// record has no liquid water, so a V1 run cannot claim one.
			bool ValidateWaterMistPhase( const Value& phase, const FireSimulationMethaneRecord& fuel,
				std::string& error )
			{
				const Value* species=phase.Find("species_id");
				const Value* kind=phase.Find("phase");
				const Value* source=phase.Find("source_fuel_record_id");
				const Value* interpolation=phase.Find("interpolation");
				double referenceK=0.0, cp=0.0, sensible=0.0;
				std::string ignored;
				if( !ExactKeys(phase,{"common_T_ref_K","interpolation","phase","source_fuel_record_id","species_id"}) ||
					!species || species->GetType()!=Value::Text || species->GetText()!="H2O(l)" ||
					!kind || kind->GetType()!=Value::Text || kind->GetText()!="aerosol_liquid" ||
					!source || source->GetType()!=Value::Text || source->GetText()!=fuel.RecordId() ||
					!interpolation || interpolation->GetType()!=Value::Text ||
						interpolation->GetText()!="nasa9_piecewise_cp_hs" ||
					!ReadFinite(phase.Find("common_T_ref_K"),referenceK) || referenceK!=fuel.ReferenceTemperatureK() )
					return Fail(error,"fire sequence aerosol water_mist_phase is not H2O(l) aerosol_liquid of its fuel record");
				if( !fuel.CpJPerKGK("H2O(l)",referenceK,cp,&ignored) ||
					!fuel.SensibleEnthalpyJPerKG("H2O(l)",referenceK,sensible,&ignored) ||
					!std::isfinite(cp) || cp<=0.0 || !std::isfinite(sensible) )
					return Fail(error,"fire sequence aerosol water_mist_phase names a fuel record without H2O(l)");
				return true;
			}

			bool ValidateAerosolThermochemistryRecord(
				const RISECBOR64::Bytes& bytes,
				const FireSimulationMethaneRecord& fuel, const bool multiphase,
				double& minimumK, double& maximumK, bool& hasCondensableStream, bool& hasWaterMistPhase,
				std::string& error )
			{
				hasCondensableStream=false;
				hasWaterMistPhase=false;
				Value record;
				if( !RISECBOR64::DecodeCanonical(bytes,record,&error) ||
					!ExactKeys(record,{"carbon_phase","condensable_stream","record_kind",
						"schema_version","status","temperature_domain_K"},
						{"water_mist_phase"}) ) return Fail(error,
						"fire sequence aerosol thermochemistry record schema is invalid");
				if( const Value* mist=record.Find("water_mist_phase") ) {
					if( !multiphase ) return Fail(error,
						"fire sequence aerosol water_mist_phase needs schema_version 3");
					if( !ValidateWaterMistPhase(*mist,fuel,error) ) return false;
					hasWaterMistPhase=true;
				}
				const Value* kind=record.Find("record_kind"), *schema=record.Find("schema_version"),
					*status=record.Find("status"), *carbon=record.Find("carbon_phase"),
					*condensable=record.Find("condensable_stream"), *domain=record.Find("temperature_domain_K");
				std::array<double,2> limits{};
				const Value* species=carbon ? carbon->Find("species_id") : nullptr;
				const Value* phase=carbon ? carbon->Find("phase") : nullptr;
				const Value* source=carbon ? carbon->Find("source_fuel_record_id") : nullptr;
				const Value* interpolation=carbon ? carbon->Find("interpolation") : nullptr;
				const Value* commonReference=carbon ? carbon->Find("common_T_ref_K") : nullptr;
				double referenceK=0.0, cp=0.0, sensible=0.0;
				const bool isMethane = (fuel.FuelId() == "methane");
				const std::string expectedStatus = isMethane ? "preview_methane_zero_yield" : "preview_gas_zero_condensable";
				const std::string expectedReason = isMethane ?
					"methane_has_no_condensable_organic_stream" : "gaseous_fuel_has_no_condensable_organic_stream";
				const bool isWoodCondensable = (fuel.FuelId() == "wood") && status &&
					status->GetType()==Value::Text && status->GetText()=="preview_wood_condensable_w2";
				if( !kind || kind->GetType()!=Value::Text || kind->GetText()!="fire-aerosol-thermochemistry-v1" ||
					!schema || schema->GetType()!=Value::UnsignedInteger || schema->GetIntegerArgument()!=1u ||
					!status || status->GetType()!=Value::Text ||
						(!isWoodCondensable && status->GetText()!=expectedStatus) ||
					!carbon || !ExactKeys(*carbon,{"common_T_ref_K","interpolation","phase",
						"source_fuel_record_id","species_id"}) ||
					!species || species->GetType()!=Value::Text || species->GetText()!="C(gr)" ||
					!phase || phase->GetType()!=Value::Text || phase->GetText()!="solid" ||
					!source || source->GetType()!=Value::Text || source->GetText()!=fuel.RecordId() ||
					!interpolation || interpolation->GetType()!=Value::Text ||
						interpolation->GetText()!="nasa9_piecewise_cp_hs" ||
					!ReadFinite(commonReference,referenceK) || referenceK!=fuel.ReferenceTemperatureK() ||
					!condensable ||
					!ReadFloatArray(domain,limits) || limits[0]!=fuel.TemperatureMinK() ||
					limits[1]!=fuel.TemperatureMaxK() ||
					!fuel.CpJPerKGK("C(gr)",referenceK,cp,&error) ||
					!fuel.SensibleEnthalpyJPerKG("C(gr)",referenceK,sensible,&error) ||
					!std::isfinite(cp) || cp<=0.0 || !std::isfinite(sensible) ) return Fail(error,
						"fire sequence aerosol thermochemistry record semantics are invalid");
				if( isWoodCondensable ) {
					const FireSim::FireCondensableSurrogateSpec& spec =
						FireSim::FireCondensableSurrogateSpec::LevoglucosanPreviewV1();
					double yieldVal=0.0, mwVal=0.0, tSatVal=0.0, pSatVal=0.0, lCvVal=0.0;
					if( !ExactKeys(*condensable,{"coupling","formula","kind","latent_heat_J_per_kg",
							"molar_mass_kg_per_kmol","p_sat_ref_Pa","t_sat_ref_K","yield_kg_per_kg_fuel"}) ||
						!condensable->Find("kind") || condensable->Find("kind")->GetType()!=Value::Text ||
							condensable->Find("kind")->GetText()!=spec.id ||
						!condensable->Find("formula") || condensable->Find("formula")->GetType()!=Value::Text ||
							condensable->Find("formula")->GetText()!=spec.formula ||
						!condensable->Find("coupling") || condensable->Find("coupling")->GetType()!=Value::Text ||
							condensable->Find("coupling")->GetText()!="one_way_companion_preview" ||
						!ReadFinite(condensable->Find("yield_kg_per_kg_fuel"),yieldVal) ||
							!(yieldVal>0.0) || yieldVal>spec.maxAllowedYieldKGPerKGFuel ||
						!ReadFinite(condensable->Find("molar_mass_kg_per_kmol"),mwVal) ||
							mwVal!=spec.molarMassKGPerKMol ||
						!ReadFinite(condensable->Find("t_sat_ref_K"),tSatVal) ||
							tSatVal!=spec.tSatRefK ||
						!ReadFinite(condensable->Find("p_sat_ref_Pa"),pSatVal) ||
							pSatVal!=spec.pSatRefPa ||
						!ReadFinite(condensable->Find("latent_heat_J_per_kg"),lCvVal) ||
							lCvVal!=spec.latentHeatJPerKG )
						return Fail(error,"fire sequence wood condensable_stream metadata is invalid");
					hasCondensableStream=true;
				} else {
					if( !ExactKeys(*condensable,{"kind","reason"}) ||
						!condensable->Find("kind") || condensable->Find("kind")->GetType()!=Value::Text ||
							condensable->Find("kind")->GetText()!="none" ||
						!condensable->Find("reason") || condensable->Find("reason")->GetType()!=Value::Text ||
							condensable->Find("reason")->GetText()!=expectedReason )
						return Fail(error,"fire sequence aerosol thermochemistry record semantics are invalid");
				}
				minimumK=limits[0]; maximumK=limits[1]; return true;
			}

			// Accepts fire-chem-none-v1 (no chem channels), fire-chem-synthetic-fixture-v1
			// (uniform unit fixture), or premixed_spectral_chem_preview_v1 (embedded CH*/C2*/CO2*
			// band SPDs within [380, 780] nm + opt-in exact 2-point Gauss quadrature).
			bool ValidateChemRecord( const RISECBOR64::Bytes& bytes, bool& hasChem,
				std::array<std::array<double,2>,3>& intervalsNM,
				std::array<FireSequenceChemBandSPD,3>& bandSPDs,
				bool& exactChemQuadrature, std::string& error )
			{
				bandSPDs = {};
				exactChemQuadrature = false;
				Value record;
				if( !RISECBOR64::DecodeCanonical(bytes,record,&error) || record.GetType()!=Value::Map )
					return Fail(error,"fire sequence chem record schema is invalid");
				const Value* kind=record.Find("record_kind");
				const Value* schema=record.Find("schema_version");
				if( !kind || kind->GetType()!=Value::Text || !schema ||
					schema->GetType()!=Value::UnsignedInteger || schema->GetIntegerArgument()!=1u )
					return Fail(error,"fire sequence chem record kind/version is invalid");
				if( kind->GetText()=="fire-chem-none-v1" ) {
					if( !ExactKeys(record,{"chem_model","provenance","record_kind","schema_version"}) )
						return Fail(error,"fire sequence chem-none record schema is invalid");
					const Value* model=record.Find("chem_model"),*provenance=record.Find("provenance");
					if( !model || model->GetType()!=Value::Text || model->GetText()!="none" ||
						!provenance || provenance->GetType()!=Value::Text || provenance->GetText().empty() )
						return Fail(error,"fire sequence chem-none record semantics are invalid");
					hasChem=false;
					intervalsNM={{{{0.0,0.0}},{{0.0,0.0}},{{0.0,0.0}}}};
					return true;
				}
				if( kind->GetText()==FirePremixedChemRecordKind ) {
					if( !ExactKeys(record,{"absolute_calibration","bands","exact_chem_quadrature",
						"provenance","record_class","record_kind","schema_version","state_domain","wavelength_unit"}) )
						return Fail(error,"fire sequence premixed chem record schema is invalid");
					const Value* recordClass=record.Find("record_class");
					const Value* bands=record.Find("bands");
					const Value* calibration=record.Find("absolute_calibration");
					const Value* provenance=record.Find("provenance");
					const Value* stateDomain=record.Find("state_domain");
					const Value* wavelengthUnit=record.Find("wavelength_unit");
					const Value* exactQuad=record.Find("exact_chem_quadrature");
					if( !recordClass || recordClass->GetType()!=Value::Text ||
						recordClass->GetText()!="PREVIEW_ONLY" || !bands ||
						bands->GetType()!=Value::Array || bands->GetArray().size()!=3u ||
						!calibration || calibration->GetType()!=Value::Text ||
						calibration->GetText()!="input_absolute_band_power_W_per_m3" ||
						!provenance || provenance->GetType()!=Value::Text || provenance->GetText().empty() ||
						!stateDomain || stateDomain->GetType()!=Value::Text ||
						stateDomain->GetText()!="finite_nonnegative_absolute_channel_values" ||
						!wavelengthUnit || wavelengthUnit->GetType()!=Value::Text ||
						wavelengthUnit->GetText()!="nm" ||
						!exactQuad || exactQuad->GetType()!=Value::Boolean )
						return Fail(error,"fire sequence premixed chem record classification is invalid");
					static const char* names[3]={"CH","C2","CO2"};
					for( unsigned int band=0; band<3u; ++band ) {
						const Value& entry=bands->GetArray()[band];
						if( !ExactKeys(entry,{"band","normalization_interval_nm","normalization_rule",
							"spd_shape","wavelengths_nm","weights"}) )
							return Fail(error,"fire sequence premixed chem band schema is invalid");
						const Value* name=entry.Find("band"),*shape=entry.Find("spd_shape"),
							*interval=entry.Find("normalization_interval_nm"),
							*normalization=entry.Find("normalization_rule"),
							*wls=entry.Find("wavelengths_nm"),*wts=entry.Find("weights");
						if( !name || name->GetType()!=Value::Text || name->GetText()!=names[band] ||
							!shape || shape->GetType()!=Value::Text || shape->GetText()!="piecewise_linear_spd" ||
							!normalization || normalization->GetType()!=Value::Text ||
							normalization->GetText()!="trapezoid_1nm_then_divide_once" ||
							!interval || interval->GetType()!=Value::Array || interval->GetArray().size()!=2u ||
							!ReadFinite(&interval->GetArray()[0],intervalsNM[band][0]) ||
							!ReadFinite(&interval->GetArray()[1],intervalsNM[band][1]) ||
							intervalsNM[band][0]<380.0 || intervalsNM[band][1]>780.0 ||
							intervalsNM[band][1]<=intervalsNM[band][0] ||
							!wls || wls->GetType()!=Value::Array || !wts || wts->GetType()!=Value::Array ||
							wls->GetArray().size()<2u || wls->GetArray().size()!=wts->GetArray().size() )
							return Fail(error,"fire sequence premixed chem band semantics are invalid");
						FireSequenceChemBandSPD& spd = bandSPDs[band];
						spd.wavelengthsNM.resize(wls->GetArray().size());
						spd.weights.resize(wts->GetArray().size());
						double maxWt = 0.0;
						for( std::size_t k=0; k<wls->GetArray().size(); ++k ) {
							if( !ReadFinite(&wls->GetArray()[k],spd.wavelengthsNM[k]) ||
								!ReadFinite(&wts->GetArray()[k],spd.weights[k]) ||
								spd.wavelengthsNM[k]<380.0 || spd.wavelengthsNM[k]>780.0 ||
								spd.weights[k]<0.0 ||
								(k>0u && spd.wavelengthsNM[k]<=spd.wavelengthsNM[k-1u]) )
								return Fail(error,"fire sequence premixed chem SPD knot is invalid");
							maxWt = std::max(maxWt,spd.weights[k]);
						}
						if( maxWt<=0.0 ) return Fail(error,"fire sequence premixed chem SPD is identically zero");
					}
					exactChemQuadrature = exactQuad->GetBoolean();
					hasChem=true;
					return true;
				}
				if( kind->GetText()!="fire-chem-synthetic-fixture-v1" ||
					!ExactKeys(record,{"absolute_calibration","bands","provenance","record_class",
						"record_kind","schema_version","state_domain","wavelength_unit"}) )
					return Fail(error,"fire sequence non-none chem record is not an approved fixture schema");
				const Value* recordClass=record.Find("record_class");
				const Value* bands=record.Find("bands");
				const Value* calibration=record.Find("absolute_calibration");
				const Value* provenance=record.Find("provenance");
				const Value* stateDomain=record.Find("state_domain");
				const Value* wavelengthUnit=record.Find("wavelength_unit");
				if( !recordClass || recordClass->GetType()!=Value::Text ||
					recordClass->GetText()!="SYNTHETIC_NON_PREDICTIVE" || !bands ||
					bands->GetType()!=Value::Array || bands->GetArray().size()!=3u ||
					!calibration || calibration->GetType()!=Value::Text ||
					calibration->GetText()!="input_absolute_band_power_W_per_m3" ||
					!provenance || provenance->GetType()!=Value::Text || provenance->GetText().empty() ||
					!stateDomain || stateDomain->GetType()!=Value::Text ||
					stateDomain->GetText()!="finite_nonnegative_absolute_channel_values" ||
					!wavelengthUnit || wavelengthUnit->GetType()!=Value::Text ||
					wavelengthUnit->GetText()!="nm" )
					return Fail(error,"fire sequence synthetic chem fixture classification is invalid");
				static const char* names[3]={"CH","C2","CO2"};
				for( unsigned int band=0; band<3u; ++band ) {
					const Value& entry=bands->GetArray()[band];
					if( !ExactKeys(entry,{"band","normalization_interval_nm","normalization_rule",
						"spd_shape"}) )
						return Fail(error,"fire sequence synthetic chem band schema is invalid");
					const Value* name=entry.Find("band"),*shape=entry.Find("spd_shape"),
						*interval=entry.Find("normalization_interval_nm"),
						*normalization=entry.Find("normalization_rule");
					if( !name || name->GetType()!=Value::Text || name->GetText()!=names[band] ||
						!shape || shape->GetType()!=Value::Text || shape->GetText()!="uniform_unit_shape" ||
						!normalization || normalization->GetType()!=Value::Text ||
						normalization->GetText()!="trapezoid_1nm_then_divide_once" ||
						!interval || interval->GetType()!=Value::Array || interval->GetArray().size()!=2u ||
						!ReadFinite(&interval->GetArray()[0],intervalsNM[band][0]) ||
						!ReadFinite(&interval->GetArray()[1],intervalsNM[band][1]) ||
						intervalsNM[band][0]<380.0 || intervalsNM[band][1]>780.0 ||
						intervalsNM[band][1]<=intervalsNM[band][0] )
						return Fail(error,"fire sequence synthetic chem band semantics are invalid");
				}
				hasChem=true;
				return true;
			}

			bool ReadTextArray( const Value* value, std::vector<std::string>& output )
			{
				if( !value || value->GetType() != Value::Array ) return false;
				output.clear();
				for( const Value& item : value->GetArray() ) {
					if( item.GetType() != Value::Text ) return false;
					output.push_back(item.GetText());
				}
				return true;
			}

			template<std::size_t N>
			bool ReadFloatArray( const Value* value, std::array<double,N>& output )
			{
				if( !value || value->GetType() != Value::Array ||
					value->GetArray().size() != N ) return false;
				for( std::size_t i=0; i<N; ++i ) {
					if( !ReadFinite(&value->GetArray()[i],output[i]) ) return false;
				}
				return true;
			}

			bool ReadDimensions( const Value* value, std::array<std::uint64_t,3>& output )
			{
				if( !value || value->GetType() != Value::Array ||
					value->GetArray().size() != 3u ) return false;
				for( std::size_t i=0; i<3u; ++i ) {
					const Value& v = value->GetArray()[i];
					if( v.GetType() != Value::UnsignedInteger || v.GetIntegerArgument() < 2u ||
						v.GetIntegerArgument() > 0x7fffffffu ) return false;
					output[i] = v.GetIntegerArgument();
				}
				return true;
			}

		#if defined(RISE_ENABLE_OPENVDB)
			bool CheckedVoxelCount( const std::array<std::uint64_t,3>& dimensions,
				const std::uint64_t limit, std::uint64_t& count )
			{
				count = 1u;
				for( const std::uint64_t dimension : dimensions ) {
					if( dimension == 0u || count > limit/dimension ) return false;
					count *= dimension;
				}
				return count <= limit;
			}
		#endif

			// ------------------------------------------------------------------
			// Path safety, channel domain checks, and OpenVDB grid extraction
			// ------------------------------------------------------------------
			// Rejects absolute, rooted, non-UTF8-NFC, or "." / ".." traversal paths.
			bool SafeRelativePath( const std::string& text )
			{
				if( text.empty() || !RISECBOR64::IsUTF8NFC(text) ) return false;
				const std::filesystem::path path(text);
				if( path.is_absolute() || path.has_root_name() || path.has_root_directory() ) {
					return false;
				}
				for( const auto& component : path ) {
					if( component == ".." || component == "." || component.empty() ) return false;
				}
				return true;
			}

			bool SameBits( const double a, const double b )
			{
				std::uint64_t aa = 0, bb = 0;
				std::memcpy(&aa,&a,sizeof(a));
				std::memcpy(&bb,&b,sizeof(b));
				return aa == bb;
			}

			bool ValidateScalarValue( const std::string& channel, const double value,
				const double temperatureMinimum, const double temperatureMaximum,
				std::string& error )
			{
				if( !std::isfinite(value) ) return Fail(error,
					"fire sequence channel contains a non-finite stored value: "+channel);
				if( channel == "temperature" ) {
					if( value <= 0.0 || value < temperatureMinimum ||
						value > temperatureMaximum ) return Fail(error,
						"fire sequence temperature is outside the common certified domain");
				} else if( channel == "carbon" || channel == "condensed" ||
					channel == "reaction" || channel.rfind("chem_",0u) == 0u ) {
					if( value < 0.0 ) return Fail(error,
						"fire sequence nonnegative channel contains a negative stored value: "+channel);
				}
				return true;
			}

#if defined(RISE_ENABLE_OPENVDB)
			// Verifies the OpenVDB grid's index-to-world transform is bit-identical
			// to the manifest's axis-aligned origin and voxel spacing.
			bool ValidateTransform( const openvdb::GridBase& grid,
				const FireSequenceChannelDescriptor& descriptor, std::string& error )
			{
				const openvdb::Vec3d p0 = grid.transform().indexToWorld(openvdb::Vec3d(0,0,0));
				const openvdb::Vec3d px = grid.transform().indexToWorld(openvdb::Vec3d(1,0,0));
				const openvdb::Vec3d py = grid.transform().indexToWorld(openvdb::Vec3d(0,1,0));
				const openvdb::Vec3d pz = grid.transform().indexToWorld(openvdb::Vec3d(0,0,1));
				for( unsigned int axis=0; axis<3u; ++axis ) {
					if( !SameBits(p0[axis],descriptor.originMeters[axis]) ) return Fail(error,
						"fire sequence OpenVDB origin differs from the manifest lattice");
				}
				const openvdb::Vec3d dx = px-p0, dy = py-p0, dz = pz-p0;
				const openvdb::Vec3d steps[3] = {dx,dy,dz};
				for( unsigned int column=0; column<3u; ++column ) {
					for( unsigned int row=0; row<3u; ++row ) {
						const double expected = row == column ?
							descriptor.voxelSizeMeters[column] : 0.0;
						if( !SameBits(steps[column][row],expected) ) return Fail(error,
							"fire sequence OpenVDB transform is not the manifest axis-aligned lattice");
					}
				}
				return true;
			}

			template<class GridType>
			bool LoadScalarGrid( const typename GridType::Ptr& grid,
				const FireSequenceChannelDescriptor& descriptor,
				const double temperatureMinimum, const double temperatureMaximum,
				FireSequenceDenseChannel& output, bool dense, std::string& error )
			{
				const double background = static_cast<double>(grid->background());
				if( descriptor.background.size() != 1u ||
					!SameBits(background,descriptor.background[0]) ||
					!ValidateScalarValue(descriptor.name,background,temperatureMinimum,
						temperatureMaximum,error) ) return error.empty() ? Fail(error,
						"fire sequence scalar background differs from its manifest") : false;

				std::uint64_t count64 = 0;
				if( !CheckedVoxelCount(descriptor.dimensions,0x7fffffffu,count64) ) return Fail(error,
					"fire sequence dense renderer lattice exceeds the supported voxel count");
				output.name = descriptor.name;
				output.vectorValues = false;
				output.dimensions = descriptor.dimensions;
				output.background = background;
				if( dense ) output.values.assign(static_cast<std::size_t>(count64),background);
				output.minimum = background;
				output.maximum = background;

				for( auto iter=grid->tree().cbeginValueAll(); iter; ++iter ) {
					const double value = static_cast<double>(*iter);
					if( !ValidateScalarValue(descriptor.name,value,temperatureMinimum,
						temperatureMaximum,error) ) return false;
					if( !iter.isValueOn() && !SameBits(value,background) ) return Fail(error,
						"fire sequence stored value-off scalar payload differs from background");
					output.minimum = std::min(output.minimum,value);
					output.maximum = std::max(output.maximum,value);
					if( !iter.isValueOn() ) continue;
					const openvdb::CoordBBox bbox = iter.getBoundingBox();
					if( bbox.min().x() < 0 || bbox.min().y() < 0 || bbox.min().z() < 0 ||
						bbox.max().x() >= static_cast<int>(descriptor.dimensions[0]) ||
						bbox.max().y() >= static_cast<int>(descriptor.dimensions[1]) ||
						bbox.max().z() >= static_cast<int>(descriptor.dimensions[2]) ) return Fail(error,
						"fire sequence active scalar topology exceeds the manifest dimensions");
					if( !dense ) continue;
					for( openvdb::CoordBBox::Iterator<true> voxel=bbox.begin(); voxel; ++voxel ) {
						const openvdb::Coord c = *voxel;
						const std::size_t linear = static_cast<std::size_t>(c.x())+
							static_cast<std::size_t>(descriptor.dimensions[0])*(
							static_cast<std::size_t>(c.y())+
							static_cast<std::size_t>(descriptor.dimensions[1])*static_cast<std::size_t>(c.z()));
						output.values[linear] = value;
					}
				}
				return true;
			}

			bool LoadVectorGrid( const openvdb::Vec3fGrid::Ptr& grid,
				const FireSequenceChannelDescriptor& descriptor,
				FireSequenceDenseChannel& output, bool dense, std::string& error )
			{
				const openvdb::Vec3f background = grid->background();
				if( descriptor.background.size() != 3u ) return Fail(error,
					"fire sequence velocity background is not a three-vector");
				for( unsigned int component=0; component<3u; ++component ) {
					const double value = static_cast<double>(background[component]);
					if( !std::isfinite(value) || !SameBits(value,descriptor.background[component]) ) {
						return Fail(error,"fire sequence velocity background differs from its manifest");
					}
				}
				std::uint64_t count64 = 0;
				if( !CheckedVoxelCount(descriptor.dimensions,0x7fffffffu/3u,count64) ) return Fail(error,
					"fire sequence dense velocity lattice exceeds the supported voxel count");
				output.name = descriptor.name;
				output.vectorValues = true;
				output.background = static_cast<double>(background[0]);
				output.dimensions = descriptor.dimensions;
				if( dense ) output.values.resize(static_cast<std::size_t>(count64)*3u);
				if( dense ) for( std::size_t i=0; i<static_cast<std::size_t>(count64); ++i ) {
					for( unsigned int c=0; c<3u; ++c ) output.values[3u*i+c] = background[c];
				}
				output.minimum = std::min({double(background[0]),double(background[1]),double(background[2])});
				output.maximum = std::max({double(background[0]),double(background[1]),double(background[2])});
				for( auto iter=grid->tree().cbeginValueAll(); iter; ++iter ) {
					const openvdb::Vec3f value = *iter;
					for( unsigned int c=0; c<3u; ++c ) {
						const double component = value[c];
						if( !std::isfinite(component) ) return Fail(error,
							"fire sequence velocity contains a non-finite component");
						if( !iter.isValueOn() && !SameBits(component,double(background[c])) ) return Fail(error,
							"fire sequence stored value-off velocity payload differs from background");
						output.minimum = std::min(output.minimum,component);
						output.maximum = std::max(output.maximum,component);
					}
					if( !iter.isValueOn() ) continue;
					const openvdb::CoordBBox bbox = iter.getBoundingBox();
					if( bbox.min().x() < 0 || bbox.min().y() < 0 || bbox.min().z() < 0 ||
						bbox.max().x() >= static_cast<int>(descriptor.dimensions[0]) ||
						bbox.max().y() >= static_cast<int>(descriptor.dimensions[1]) ||
						bbox.max().z() >= static_cast<int>(descriptor.dimensions[2]) ) return Fail(error,
						"fire sequence active velocity topology exceeds the manifest dimensions");
					if( !dense ) continue;
					for( openvdb::CoordBBox::Iterator<true> voxel=bbox.begin(); voxel; ++voxel ) {
						const openvdb::Coord c = *voxel;
						const std::size_t linear = static_cast<std::size_t>(c.x())+
							static_cast<std::size_t>(descriptor.dimensions[0])*(
							static_cast<std::size_t>(c.y())+
							static_cast<std::size_t>(descriptor.dimensions[1])*static_cast<std::size_t>(c.z()));
						for( unsigned int component=0; component<3u; ++component )
							output.values[3u*linear+component] = value[component];
					}
				}
				return true;
			}
			template<class Grid>
			bool AppendNativeGrid(const Grid& grid,const FireSequenceChannelDescriptor& d,
				std::size_t& budget,Simulation::GridFrame& frame,std::string& error)
			{
				const openvdb::CoordBBox bounds(openvdb::Coord(0),openvdb::Coord(
					static_cast<int>(d.dimensions[0]-1),static_cast<int>(d.dimensions[1]-1),
					static_cast<int>(d.dimensions[2]-1)));
				Simulation::GridChannel channel;
				if(!Simulation::ExtractVDBGrid(grid,d.units,&bounds,budget,channel,error)) return false;
				frame.channels.push_back(std::move(channel));
				return true;
			}

#endif
		}

		// ==================================================================
		// Deterministic OpenVDB archive UUID canonicalization
		// ==================================================================
		// Zeros the 36-byte ASCII UUID at VDB header offset 21, hashes the file
		// with SHA-256, and writes back an uppercase UUID derived from the digest.
		bool CanonicalizeOpenVDBFileIdentity( const std::string& path, std::string& error )
		{
			std::ifstream input(path,std::ios::binary);
			if( !input ) return Fail(error,"fire sequence producer cannot open its OpenVDB frame");
			input.seekg(0,std::ios::end);
			const std::streampos end=input.tellg();
			input.seekg(0,std::ios::beg);
			if( end < 57 ) return Fail(error,"fire sequence producer OpenVDB header is truncated");
			RISECBOR64::Bytes bytes(static_cast<std::size_t>(end));
			input.read(reinterpret_cast<char*>(bytes.data()),end);
			if( !input || bytes[0]!=0x20u || bytes[1]!=0x42u || bytes[2]!=0x44u ||
				bytes[3]!=0x56u || bytes[20]!=1u ) return Fail(error,
				"fire sequence producer OpenVDB header is unsupported");
			static const std::size_t uuidOffset=21u,uuidSize=36u;
			for( std::size_t i=0;i<uuidSize;++i ) {
				const unsigned char value=bytes[uuidOffset+i];
				const bool hyphen=i==8u||i==13u||i==18u||i==23u;
				if( hyphen ? value!='-' : !std::isxdigit(value) ) return Fail(error,
					"fire sequence producer OpenVDB UUID field is malformed");
				bytes[uuidOffset+i]=hyphen?static_cast<unsigned char>('-'):
					static_cast<unsigned char>('0');
			}
			const std::string digest=RISECBOR64::SHA256Hex(bytes);
			std::string uuid;
			for( std::size_t i=0;i<32u;++i ) {
				if( i==8u||i==12u||i==16u||i==20u ) uuid.push_back('-');
				uuid.push_back(static_cast<char>(std::toupper(
					static_cast<unsigned char>(digest[i]))));
			}
			std::fstream output(path,std::ios::binary|std::ios::in|std::ios::out);
			if( !output ) return Fail(error,"fire sequence producer cannot canonicalize its OpenVDB frame");
			output.seekp(static_cast<std::streamoff>(uuidOffset));
			output.write(uuid.data(),static_cast<std::streamsize>(uuid.size()));
			return static_cast<bool>(output) || Fail(error,
				"fire sequence producer failed to publish its content-derived OpenVDB identity");
		}

		// ==================================================================
		// FireSequenceManifest: envelope validation, time map, and VDB load
		// ==================================================================
		bool FireSequenceManifest::LoadCanonicalEnvelope(
			const RISECBOR64::Bytes& envelope, const std::string& manifestDirectory,
			std::string& error )
		{
			return LoadEnvelope(envelope,manifestDirectory,false,error);
		}

		bool FireSequenceManifest::LoadFrameTemplate(
			const RISECBOR64::Bytes& envelope, std::string& error )
		{
			return LoadEnvelope(envelope,std::string(),true,error);
		}

		// Decodes and cryptographically verifies {payload, sequence_id}, producer
		// qualification/evidence/reason-code rules, all embedded records, case-record
		// binding, channel lattice/velocity-halo alignment, and (unless frameTemplate)
		// contiguous frame descriptors. Resets *this on entry.
		bool FireSequenceManifest::LoadEnvelope(
			const RISECBOR64::Bytes& envelope, const std::string& manifestDirectory,
			const bool frameTemplate, std::string& error )
		{
			*this = FireSequenceManifest();
			Value root;
			if( !Simulation::CanDecodeCanonicalRecord(envelope,256u*1024u*1024u) ||
				!RISECBOR64::DecodeCanonical(envelope,root,&error) ||
				!ExactKeys(root,{"payload","sequence_id"}) ) return Fail(error,
				"fire sequence envelope is not canonical {payload,sequence_id}");
			const Value* payload = root.Find("payload");
			const Value* sequenceId = root.Find("sequence_id");
			if( !payload || payload->GetType() != Value::Map || !sequenceId ||
				sequenceId->GetType() != Value::Text || !IsDigest(sequenceId->GetText()) ||
				payload->Find("sequence_id") ) return Fail(error,
				"fire sequence envelope has an invalid identity placement");
			if( !RISECBOR64::Encode(*payload,canonicalPayload_,&error) ||
				RISECBOR64::SHA256Hex(canonicalPayload_) != sequenceId->GetText() ) return Fail(error,
				"fire sequence_id does not bind the canonical payload bytes");

			const bool payloadKeys = frameTemplate ?
				ExactKeys(*payload,{"aerosol_thermochemistry_record","aerosol_thermochemistry_record_id","case_record","case_record_id",
				"channels","chem_record","end_policy","fuel_record","fuel_record_id",
				"chem_record_id",
				"frame_encoding",
				"gas_opacity_record","gas_opacity_record_id","gas_thermochemistry_record",
				"gas_thermochemistry_record_id","gate_evidence_ids",
				"optical_record","optical_record_id","outside_halo_policy","physical_mapping",
				"producer_build_id","producer_build_v1","producer_reason_codes","qdot_ref_W",
				"scene_translation_m","scene_unit_meters",
				"schema_version","source_kind","source_qualification","temperature_domain_K",
				"time_map","transport_closure_record","transport_closure_record_id",
				"velocity_halo_width_m"},{"producer_numerical_policy","producer_numerical_policy_id",
				"fuel_record_v2","fuel_record_v2_id"}) :
				ExactKeys(*payload,{"aerosol_thermochemistry_record","aerosol_thermochemistry_record_id","case_record","case_record_id",
				"channels","chem_record","end_policy","frames","fuel_record","fuel_record_id",
				"chem_record_id",
				"first_frame_index","frame_count",
				"frame_encoding",
				"gas_opacity_record","gas_opacity_record_id","gas_thermochemistry_record",
				"gas_thermochemistry_record_id","gate_evidence_ids",
				"last_frame_index",
				"optical_record","optical_record_id","outside_halo_policy","physical_mapping",
				"producer_build_id","producer_build_v1","producer_reason_codes","qdot_ref_W",
				"scene_translation_m","scene_unit_meters",
				"schema_version","source_kind","source_qualification","temperature_domain_K",
				"time_map","transport_closure_record","transport_closure_record_id",
				"velocity_halo_width_m"},{"producer_numerical_policy","producer_numerical_policy_id",
				"fuel_record_v2","fuel_record_v2_id"});
			if( !payloadKeys ) return Fail(error,
				"fire sequence payload is outside schema_version 1");
			const Value* schema = payload->Find("schema_version");
			if( !schema || schema->GetType() != Value::UnsignedInteger ||
				(schema->GetIntegerArgument() != FireSequenceSchemaDry &&
				 schema->GetIntegerArgument() != FireSequenceSchemaPremixed &&
				 schema->GetIntegerArgument() != FireSequenceSchemaMultiphase) ) return Fail(error,
				"fire sequence schema_version is unsupported");
			schemaVersion_ = schema->GetIntegerArgument();
			const bool multiphase = schemaVersion_ == FireSequenceSchemaMultiphase;

			const Value* sourceKind = payload->Find("source_kind");
			const Value* mapping = payload->Find("physical_mapping");
			const Value* qualification = payload->Find("source_qualification");
			if( !sourceKind || sourceKind->GetType() != Value::Text ||
				!mapping || mapping->GetType() != Value::Text ||
				!qualification || qualification->GetType() != Value::Text ) return Fail(error,
				"fire sequence producer qualification fields are not text");
			sourceKind_ = sourceKind->GetText();
			physicalMapping_ = mapping->GetText();
			sourceQualification_ = qualification->GetText();
			if( sourceKind_ != "rise_simulation" && sourceKind_ != "qualified_external" &&
				sourceKind_ != "heuristic_import" ) return Fail(error,"fire sequence source_kind is unknown");
			// No normalized-field profile has been ratified in this renderer.  A
			// free-form heuristic tag cannot turn normalized bytes into SI values.
			if( physicalMapping_ != "absolute_si" ) return Fail(error,
				"fire sequence physical_mapping profile is unsupported");
			if( sourceQualification_ != "predictive_qualified" &&
				sourceQualification_ != "preview_only" ) return Fail(error,
				"fire sequence source_qualification is unknown");
			if( sourceQualification_ == "predictive_qualified" &&
				(sourceKind_ == "heuristic_import" || physicalMapping_ != "absolute_si") ) return Fail(error,
				"predictive-qualified sequence has a heuristic source or mapping");
			// Schema 1 and 2 frames are OpenVDB files; schema 3 frames are native grid.v1
			// payloads, which only a simulation cache carries (its physical records hold the
			// sequence as a frame template), so a schema 3 frame list is refused.
			const Value* frameEncoding = payload->Find("frame_encoding");
			if( !frameEncoding || frameEncoding->GetType() != Value::Text ||
				frameEncoding->GetText() != (multiphase ? "grid.v1" : "openvdb-v1") ) return Fail(error,
				"fire sequence frame_encoding is unsupported");
			frameEncoding_ = frameEncoding->GetText();
			if( multiphase && !frameTemplate ) return Fail(error,
				"a schema_version 3 (grid.v1) fire sequence is carried only by a native simulation cache");

			const Value* producerBuild = payload->Find("producer_build_v1");
			const Value* producerBuildId = payload->Find("producer_build_id");
			Value decodedBuild;
			if( !producerBuild || producerBuild->GetType() != Value::ByteString ||
				!producerBuildId || producerBuildId->GetType() != Value::Text ||
				!Simulation::CanDecodeCanonicalRecord(producerBuild->GetBytes(),256u*1024u*1024u) ||
				!RISECBOR64::DecodeCanonical(producerBuild->GetBytes(),decodedBuild,&error) ||
				decodedBuild.GetType() != Value::Map ||
				!FrameStoreOutput::ValidateRendererBuildIdentityV1(
					producerBuild->GetBytes(),error) ||
				RISECBOR64::SHA256Hex(producerBuild->GetBytes()) != producerBuildId->GetText() ) {
				return Fail(error,"fire sequence producer_build_id does not bind canonical build bytes");
			}
			producerBuildId_ = producerBuildId->GetText();
			if( !ReadTextArray(payload->Find("gate_evidence_ids"),gateEvidenceIds_) ||
				!std::is_sorted(gateEvidenceIds_.begin(),gateEvidenceIds_.end()) ||
				std::adjacent_find(gateEvidenceIds_.begin(),gateEvidenceIds_.end()) != gateEvidenceIds_.end() ) {
				return Fail(error,"fire sequence gate-evidence IDs are not sorted unique text");
			}
			if( sourceQualification_ == "predictive_qualified" && gateEvidenceIds_.empty() ) return Fail(error,
				"predictive-qualified sequence lacks gate evidence");
			for( const std::string& id : gateEvidenceIds_ ) if( !IsDigest(id) ) return Fail(error,
				"fire sequence gate-evidence ID is not a SHA-256 digest");
			std::vector<std::string> producerReasons;
			if( !ReadTextArray(payload->Find("producer_reason_codes"),producerReasons) ||
				!std::is_sorted(producerReasons.begin(),producerReasons.end()) ||
				std::adjacent_find(producerReasons.begin(),producerReasons.end()) != producerReasons.end() ) {
				return Fail(error,"fire sequence producer reason codes are not sorted unique text");
			}
			for( const std::string& reason : producerReasons ) if( reason.empty() ) return Fail(error,
				"fire sequence producer reason code is empty");
			if( sourceQualification_ == "predictive_qualified" && !producerReasons.empty() ) return Fail(error,
				"predictive-qualified sequence carries producer reason codes");
			if( sourceQualification_ == "preview_only" && producerReasons.empty() ) return Fail(error,
				"preview-only sequence lacks a producer reason code");
			const bool caseGridBound=std::binary_search(producerReasons.begin(),producerReasons.end(),
				"case_grid_bound");

			const std::pair<const char*,const char*> embeddedRecords[] = {
				{"aerosol_thermochemistry_record","aerosol_thermochemistry_record_id"},
				{"chem_record","chem_record_id"},{"gas_opacity_record","gas_opacity_record_id"},
				{"fuel_record","fuel_record_id"},
				{"gas_thermochemistry_record","gas_thermochemistry_record_id"},
				{"optical_record","optical_record_id"},
				{"transport_closure_record","transport_closure_record_id"}
			};
			std::vector<std::string> embeddedRecordIds;
			for( const auto& fields : embeddedRecords ) {
				const Value* bytes = payload->Find(fields.first);
				const Value* id = payload->Find(fields.second);
				Value record;
				if( !bytes || bytes->GetType() != Value::ByteString || bytes->GetBytes().empty() ||
					!Simulation::CanDecodeCanonicalRecord(bytes->GetBytes(),256u*1024u*1024u) ||
				!RISECBOR64::DecodeCanonical(bytes->GetBytes(),record,&error) ||
					record.GetType() != Value::Map || !id || id->GetType() != Value::Text ||
					id->GetText() != RISECBOR64::SHA256Hex(bytes->GetBytes()) ) return Fail(error,
					std::string("fire sequence embedded record identity is invalid: ")+fields.first);
				embeddedRecords_[fields.first] = bytes->GetBytes();
				 embeddedRecordIds.push_back(id->GetText());
			}
			const Value* numericalPolicy=payload->Find("producer_numerical_policy");
			const Value* numericalPolicyId=payload->Find("producer_numerical_policy_id");
			if( numericalPolicy || numericalPolicyId ) {
				if( !numericalPolicy || numericalPolicy->GetType()!=Value::ByteString ||
					numericalPolicy->GetBytes().empty() || !numericalPolicyId ||
					numericalPolicyId->GetType()!=Value::Text ||
					RISECBOR64::SHA256Hex(numericalPolicy->GetBytes())!=numericalPolicyId->GetText() )
					return Fail(error,"fire sequence numerical policy identity is invalid");
				embeddedRecords_["producer_numerical_policy"]=numericalPolicy->GetBytes();
				embeddedRecordIds.push_back(numericalPolicyId->GetText());
			}
			opticalRecord_ = payload->Find("optical_record")->GetBytes();
			// Phase 3 V2 manifest shape (integrator decision 2026-12-14): a V2 run keeps the
			// fire-case-v1 envelope on the fuel's V1 record.  "fuel_record" is always that V1
			// record (the case is validated against it); a V2 manifest -- schema_version 3 with
			// "fuel_record_v2" -- adds the fuel's V2 counterpart, and its gas thermochemistry,
			// transport and aerosol records are the V2 ones that counterpart selects.  The case's
			// referenced_record_ids name every embedded record, the V2 ones included.
			FireSimulationMethaneRecord fuelRecord;
			if( !fuelRecord.LoadCanonicalRecord(embeddedRecords_["fuel_record"],&error,FireRecordSchema::V1) ) {
				return Fail(error,"fire sequence fuel record is not semantically valid: "+error);
			}
			const Value* fuelV2Bytes=payload->Find("fuel_record_v2");
			const Value* fuelV2Id=payload->Find("fuel_record_v2_id");
			const bool v2Manifest = fuelV2Bytes || fuelV2Id;
			FireSimulationMethaneRecord fuelRecordV2;
			if( v2Manifest ) {
				if( !multiphase ) return Fail(error,"a V2 fire sequence (fuel_record_v2) needs schema_version 3");
				if( !fuelV2Bytes || fuelV2Bytes->GetType()!=Value::ByteString || !fuelV2Id ||
					fuelV2Id->GetType()!=Value::Text ||
					RISECBOR64::SHA256Hex(fuelV2Bytes->GetBytes())!=fuelV2Id->GetText() )
					return Fail(error,"fire sequence embedded record identity is invalid: fuel_record_v2");
				if( !fuelRecordV2.LoadCanonicalRecord(fuelV2Bytes->GetBytes(),&error,FireRecordSchema::V2) )
					return Fail(error,"fire sequence V2 fuel record is not semantically valid: "+error);
				const FireSimulationMethaneRecord* counterpart =
					FireSimulationMethaneRecord::FindPhysicalFuelV2ById(fuelRecord.FuelId());
				if( !counterpart || counterpart->RecordId()!=fuelRecordV2.RecordId() ) return Fail(error,
					"fire sequence fuel_record_v2 is not the V2 counterpart of its V1 fuel record");
				embeddedRecords_["fuel_record_v2"]=fuelV2Bytes->GetBytes();
				embeddedRecordIds.push_back(fuelV2Id->GetText());
			}
			// The thermochemistry the state lives on: the V2 record in a V2 manifest.
			const FireSimulationMethaneRecord& thermoFuel = v2Manifest ? fuelRecordV2 : fuelRecord;
			double ambientTemperatureK = fuelRecord.ReferenceTemperatureK();
			double aerosolMinimumK=0.0,aerosolMaximumK=0.0;
			bool hasCondensableStream=false, hasWaterMistPhase=false;
			if( !ValidateAerosolThermochemistryRecord(
				embeddedRecords_["aerosol_thermochemistry_record"],thermoFuel,multiphase,aerosolMinimumK,
				aerosolMaximumK,hasCondensableStream,hasWaterMistPhase,error) || !ValidateChemRecord(embeddedRecords_["chem_record"],
				hasChemChannels_,chemNormalizationIntervalsNM_,chemBandSPDs_,exactChemQuadrature_,error) ) return false;
			// A V2 manifest carries its condensed water (the aerosol water_mist_phase); only a V2
			// manifest can (a V1 fuel record has no H2O(l)).  Its transport is the V2 record of
			// the fuel (clamped lookups); every other sequence embeds the V1 transport.
			if( v2Manifest && !hasWaterMistPhase ) return Fail(error,
				"a V2 fire sequence needs the aerosol water_mist_phase");
			{
				FireSimulationTransportRecord transport;
				std::string transportError;
				if( v2Manifest ) {
					if( !transport.LoadCanonicalRecord(embeddedRecords_["transport_closure_record"],&transportError,
							FireRecordSchema::V2) ||
						transport.RecordId()!=FireSimulationTransportRecord::ForFuel(fuelRecordV2).RecordId() )
						return Fail(error,"a V2 fire sequence needs its fuel's V2 transport record");
				} else if( transport.LoadCanonicalRecord(embeddedRecords_["transport_closure_record"],&transportError,
						FireRecordSchema::Any) && transport.SchemaVersion()>=2u ) {
					return Fail(error,"a V1 fire sequence embeds a schema_version 2 (V2) transport record");
				}
			}
			if( schemaVersion_ != FireSequenceSchemaPremixed && (exactChemQuadrature_ || chemBandSPDs_[0].IsPopulated()) )
				return Fail(error,"schema_version "+std::to_string(schemaVersion_)+
					" fire sequence cannot carry premixed spectral chem SPDs");
			if( hasChemChannels_ && sourceQualification_!="preview_only" ) return Fail(error,
				"synthetic chemistry fixture cannot qualify a predictive sequence");
			if( hasCondensableStream && sourceQualification_!="preview_only" ) return Fail(error,
				"condensable organics preview surrogate cannot qualify a predictive sequence (condensed_organics_ir_unclosed)");
			if( !ReadFinite(payload->Find("scene_unit_meters"),sceneUnitMeters_) ||
				sceneUnitMeters_ <= 0.0 ||
				!ReadFloatArray(payload->Find("scene_translation_m"),sceneTranslation_) ) {
				return Fail(error,"fire sequence scene-unit/translation placement is invalid");
			}
			for( const char* key : {"case_record_id","fuel_record_id"} ) {
				const Value* id = payload->Find(key);
				if( !id || id->GetType() != Value::Text || !IsDigest(id->GetText()) ) return Fail(error,
					std::string("fire sequence record ID is invalid: ")+key);
			}
			const Value* caseBytes=payload->Find("case_record");
			if( !caseBytes || caseBytes->GetType()!=Value::ByteString ) return Fail(error,
				"fire sequence case record is not embedded canonical bytes");
			FireCase::RecordV1 caseRecord;
			if( !Simulation::CanDecodeCanonicalRecord(caseBytes->GetBytes(),256u*1024u*1024u) ||
				!FireCase::ValidateMethaneEnvelopeV1(caseBytes->GetBytes(),fuelRecord,caseRecord,error) ||
				caseRecord.caseRecordId!=payload->Find("case_record_id")->GetText() ) return Fail(error,
				"fire sequence case_record_id does not bind the embedded case record");
			std::sort(embeddedRecordIds.begin(),embeddedRecordIds.end());
			embeddedRecordIds.erase(std::unique(embeddedRecordIds.begin(),embeddedRecordIds.end()),
				embeddedRecordIds.end());
			if(caseRecord.referencedRecordIds!=embeddedRecordIds) {
				std::ostringstream mismatch;
				mismatch << "fire sequence embedded records differ from the case referenced_record_ids: case=";
				for(const std::string& id:caseRecord.referencedRecordIds) mismatch << id << ',';
				mismatch << " embedded=";
				for(const std::string& id:embeddedRecordIds) mismatch << id << ',';
				return Fail(error,mismatch.str());
			}
			Value caseEnvelope;
			if( !RISECBOR64::DecodeCanonical(caseBytes->GetBytes(),caseEnvelope,&error) ) return false;
			const Value* casePayload=caseEnvelope.Find("payload");
			const Value* derived=casePayload?casePayload->Find("derived"):nullptr;
			const Value* qdot=derived?derived->Find("qdot_ref_W"):nullptr;
			if( !ReadFinite(payload->Find("qdot_ref_W"),referenceHeatReleaseRateW_) ||
				referenceHeatReleaseRateW_<=0.0 || !qdot || qdot->GetType()!=Value::Float64 ||
				qdot->GetFloat()!=referenceHeatReleaseRateW_ ) return Fail(error,
				"fire sequence Qdot_ref echo differs from the case record");
			caseRecordId_=caseRecord.caseRecordId;
			// Schema 3 checks the temperature background against the case's own ambient
			// (Appendix A §4.2 item 1); schema 1 and 2 keep the fuel-record reference,
			// which is the V1 case ambient by construction (FireCase pilotAmbientTemperatureK).
			if( multiphase ) ambientTemperatureK=caseRecord.derived.pilotAmbientTemperatureK;

			const Value* timeMap = payload->Find("time_map");
			if( !timeMap || !ExactKeys(*timeMap,{"alpha","delta_t_frame","i0",
				"t0","t_scene_0"}) ||
				!ReadFinite(timeMap->Find("t0"),timeMap_.simulationTimeOrigin) ||
				!ReadFinite(timeMap->Find("alpha"),timeMap_.sceneToSimulationScale) ||
				!ReadFinite(timeMap->Find("t_scene_0"),timeMap_.sceneTimeOrigin) ||
				!ReadFinite(timeMap->Find("delta_t_frame"),timeMap_.frameStepSeconds) ||
				!ReadSigned(timeMap->Find("i0"),timeMap_.firstFrameIndex) ||
				timeMap_.sceneToSimulationScale == 0.0 || timeMap_.frameStepSeconds <= 0.0 ) {
				return Fail(error,"fire sequence time map is invalid");
			}
			if(timeMap_.frameStepSeconds!=1.0/caseRecord.authored.outputFramesPerS)
				return Fail(error,"fire sequence frame cadence differs from the case output cadence");
			const Value* endPolicy = payload->Find("end_policy");
			const Value* outsideHalo = payload->Find("outside_halo_policy");
			if( !endPolicy || endPolicy->GetType() != Value::Text ||
				(endPolicy->GetText() != "hold" && endPolicy->GetText() != "error") ||
				!outsideHalo || outsideHalo->GetType() != Value::Text ||
				outsideHalo->GetText() != "reject_outside_declared_halo" ||
				!ReadFinite(payload->Find("velocity_halo_width_m"),velocityHaloWidthMeters_) ||
				velocityHaloWidthMeters_ < 0.0 ) return Fail(error,
				"fire sequence end or velocity-halo policy is invalid");
			endPolicy_ = endPolicy->GetText();
			outsideHaloPolicy_ = outsideHalo->GetText();
			std::array<double,2> temperatureDomain{};
			if( !ReadFloatArray(payload->Find("temperature_domain_K"),temperatureDomain) ||
				temperatureDomain[0] <= 0.0 || temperatureDomain[1] <= temperatureDomain[0] ) {
				return Fail(error,"fire sequence temperature domain is invalid");
			}
			temperatureDomainMinimumK_ = temperatureDomain[0];
			temperatureDomainMaximumK_ = temperatureDomain[1];
			if( temperatureDomainMinimumK_ < aerosolMinimumK ||
				temperatureDomainMaximumK_ > aerosolMaximumK ) return Fail(error,
				"fire sequence common temperature domain exceeds aerosol thermochemistry support");
			if( multiphase ) {
				// Schema 3 thermodynamic state domain (Appendix A section 4.2 item 1, decision 2):
				// the declared domain is exactly the intersection of the fuel, gas-thermochemistry
				// and aerosol-thermochemistry record domains, within [250, 5000] K.  Transport and
				// opacity are validated against their own (clamped, in V2) lookup subdomains, not
				// here.  Job::AddFireMedium requires the declared domain to equal the
				// intersection that includes transport and opacity for every cache except a
				// preview_only schema 3 steam cache that binds its steam (Phase 2); predictive
				// schema 3 records wait for the Phase 3 clamped V2 records.
				// The gas thermochemistry is a V1 record, or (a V2 manifest only) the gas phase of a V2 record.
				double gasMinimumK=0.0, gasMaximumK=0.0;
				{
					FireSimulationThermochemistryRecord gas;
					FireSimulationPhaseThermochemistryRecordV2 gasV2;
					std::string v1Error, v2Error;
					if( !v2Manifest && gas.LoadCanonicalRecord(embeddedRecords_["gas_thermochemistry_record"],&v1Error) ) {
						gasMinimumK=gas.TemperatureMinK(); gasMaximumK=gas.TemperatureMaxK();
					} else if( v2Manifest &&
						gasV2.LoadCanonicalRecord(embeddedRecords_["gas_thermochemistry_record"],&v2Error) &&
						gasV2.RecordPhase()==FireSimulationPhaseThermochemistryRecordV2::Phase::Gas &&
						gasV2.RecordId()==FireSimulationPhaseThermochemistryRecordV2::GasV2(fuelRecordV2.FuelId()).RecordId() ) {
						gasMinimumK=gasV2.TemperatureMinK(); gasMaximumK=gasV2.TemperatureMaxK();
					} else return Fail(error,"fire sequence gas thermochemistry record is not semantically valid: "+
						v1Error+(v2Error.empty() ? std::string() : "; as a V2 gas record: "+v2Error));
				}
				const double stateMinimumK = std::max({thermoFuel.TemperatureMinK(),gasMinimumK,aerosolMinimumK});
				const double stateMaximumK = std::min({thermoFuel.TemperatureMaxK(),gasMaximumK,aerosolMaximumK});
				if( temperatureDomainMinimumK_ != stateMinimumK || temperatureDomainMaximumK_ != stateMaximumK )
					return Fail(error,"schema_version 3 fire sequence temperature domain is not the intersection "
						"of its fuel, gas and aerosol thermochemistry records");
				if( temperatureDomainMinimumK_ < 250.0 || temperatureDomainMaximumK_ > 5000.0 ) return Fail(error,
					"schema_version 3 fire sequence temperature domain exceeds the common [250, 5000] K state domain");
			}

			const Value* channels = payload->Find("channels");
			if( !channels || channels->GetType() != Value::Array || channels->GetArray().empty() ) {
				return Fail(error,"fire sequence channels are empty");
			}
			std::set<std::string> channelNames;
			for( const Value& item : channels->GetArray() ) {
				if( !ExactKeys(item,{"background_value","core_face_bounds_m","dimensions",
					"name","origin_m","temporal_semantics","units","value_type","voxel_size_m"}) ) {
					return Fail(error,"fire sequence channel descriptor is outside schema_version 1");
				}
				FireSequenceChannelDescriptor descriptor;
				const Value* name = item.Find("name");
				const Value* type = item.Find("value_type");
				const Value* units = item.Find("units");
				const Value* semantics = item.Find("temporal_semantics");
				if( !name || name->GetType() != Value::Text || !type || type->GetType() != Value::Text ||
					!units || units->GetType() != Value::Text || !semantics ||
					semantics->GetType() != Value::Text || !channelNames.insert(name->GetText()).second ) {
					return Fail(error,"fire sequence channel name/type/units/semantics are invalid");
				}
				descriptor.name = name->GetText();
				descriptor.valueType = type->GetText();
				descriptor.units = units->GetText();
				descriptor.temporalSemantics = semantics->GetText();
				if( (descriptor.valueType != "float32" && descriptor.valueType != "vec3_float32") ||
					(descriptor.temporalSemantics != "frozen_material_advection" &&
					 descriptor.temporalSemantics != "derived_eulerian_source" &&
					 descriptor.temporalSemantics != "static") ||
					!ReadDimensions(item.Find("dimensions"),descriptor.dimensions) ||
					!ReadFloatArray(item.Find("origin_m"),descriptor.originMeters) ||
					!ReadFloatArray(item.Find("voxel_size_m"),descriptor.voxelSizeMeters) ||
					!ReadFloatArray(item.Find("core_face_bounds_m"),descriptor.coreFaceBoundsMeters) ) {
					return Fail(error,"fire sequence channel lattice is invalid");
				}
				const bool materialChannel = descriptor.name=="carbon" ||
					descriptor.name=="temperature" || descriptor.name=="condensed" ||
					(multiphase && descriptor.name=="steam");
				const bool sourceChannel = descriptor.name=="reaction" ||
					descriptor.name.rfind("chem_",0u)==0u;
				if( (materialChannel && descriptor.temporalSemantics!="frozen_material_advection") ||
					(sourceChannel && descriptor.temporalSemantics!="derived_eulerian_source") ||
					(descriptor.name=="velocity" &&
						descriptor.temporalSemantics!="frozen_material_advection" &&
						descriptor.temporalSemantics!="static") ) {
					return Fail(error,"fire sequence channel temporal semantics differ from its role");
				}
				for( unsigned int axis=0; axis<3u; ++axis ) if( descriptor.voxelSizeMeters[axis] <= 0.0 ) {
					return Fail(error,"fire sequence channel voxel size is non-positive");
				}
				const Value* background = item.Find("background_value");
				if( !background || background->GetType() != Value::Array ||
					background->GetArray().size() != (descriptor.valueType == "vec3_float32" ? 3u : 1u) ) {
					return Fail(error,"fire sequence channel background has the wrong shape");
				}
				for( const Value& component : background->GetArray() ) {
					double value = 0.0;
					if( !ReadFinite(&component,value) ) return Fail(error,
						"fire sequence channel background is non-finite");
					descriptor.background.push_back(value);
				}
				if( descriptor.valueType == "float32" && !ValidateScalarValue(descriptor.name,
					descriptor.background[0],temperatureDomainMinimumK_,temperatureDomainMaximumK_,error) ) {
					return false;
				}
				if( descriptor.name == "temperature" ) {
					if( !SameBits(descriptor.background[0],ambientTemperatureK) ) return Fail(error,
						multiphase ? "fire sequence temperature background is not the case ambient temperature" :
						"fire sequence temperature background is not the fuel-record ambient temperature");
				} else if( descriptor.name == "velocity" ) {
					for( const double component : descriptor.background ) if( !SameBits(component,0.0) )
						return Fail(error,"fire sequence velocity background is not +0");
				} else {
					if( !SameBits(descriptor.background[0],0.0) ) return Fail(error,
						"fire sequence scalar background is not +0");
				}
				channels_.push_back(descriptor);
			}
			if( !channelNames.count("carbon") || !channelNames.count("temperature") ) return Fail(error,
				"fire sequence lacks the mandatory carbon/temperature channels");
			if(caseGridBound) {
				const auto carbon=std::find_if(channels_.begin(),channels_.end(),
					[](const FireSequenceChannelDescriptor& channel){return channel.name=="carbon";});
				if(carbon==channels_.end() || carbon->dimensions[0]!=caseRecord.derived.nx ||
					carbon->dimensions[1]!=caseRecord.derived.ny ||
					carbon->dimensions[2]!=caseRecord.derived.nz ||
					carbon->voxelSizeMeters[0]!=caseRecord.derived.cellWidthM ||
					carbon->voxelSizeMeters[1]!=caseRecord.derived.cellWidthM ||
					carbon->voxelSizeMeters[2]!=caseRecord.derived.cellWidthM) return Fail(error,
					"fire sequence lattice differs from the case-derived grid");
			}
			const std::set<std::string> allowedChannels = {"carbon","temperature","condensed",
				"reaction","chem_CH","chem_C2","chem_CO2","velocity"};
			// Schema 3 adds the optional "steam" channel: for a V1 wet companion run the water
			// vapour beyond the core gas; for a V2 run the H2O(l) mist (its Eulerian liquid water,
			// the aerosol record's water_mist_phase), not its vapour.
			for( const std::string& name : channelNames ) if( !allowedChannels.count(name) &&
				!(multiphase && name == "steam") ) return Fail(error,
				"fire sequence declares an unknown channel");
			// Schema 3 pairs the steam channel with the aerosol record's water_mist_phase
			// (H2O(l), aerosol_liquid): a V2 run's steam channel is that liquid mist.
			// Steam without it is the V1 wet companion's (Phase 2), which stays preview_only
			// (owner decision 2026-12-14).  Predictive qualification of any schema 3 cache
			// fails closed in AttachSolverCache, not here, so a qualified record inside a
			// preview cache plays as preview_only like every other record.
			if( hasWaterMistPhase && !channelNames.count("steam") ) return Fail(error,
				"fire sequence aerosol water_mist_phase needs its steam channel");
			if( channelNames.count("steam") && !hasWaterMistPhase && sourceQualification_ != "preview_only" )
				return Fail(error,"a steam channel without the aerosol water_mist_phase is the preview_only V1 wet "
					"companion and cannot qualify a predictive sequence");
			const bool anyChem = channelNames.count("chem_CH") || channelNames.count("chem_C2") ||
				channelNames.count("chem_CO2");
			if( anyChem && !(channelNames.count("chem_CH") && channelNames.count("chem_C2") &&
				channelNames.count("chem_CO2")) ) return Fail(error,
				"fire sequence chem channels are not the required all-or-none triplet");
			if( anyChem != hasChemChannels_ ) return Fail(error,
				"fire sequence chem channels do not match the embedded chem record variant");
			const bool hasCondensedChannel = channelNames.count("condensed") != 0u;
			if( hasCondensedChannel != hasCondensableStream ) return Fail(error,
				"fire sequence condensed channel does not match the embedded aerosol condensable_stream variant");
			const auto channelByName = [this](const char* name) -> const FireSequenceChannelDescriptor* {
				for( const FireSequenceChannelDescriptor& channel : channels_ )
					if( channel.name == name ) return &channel;
				return nullptr;
			};
			const auto requireScalar = [&error,&channelByName](const char* name, const char* units) {
				const FireSequenceChannelDescriptor* channel = channelByName(name);
				if( !channel ) return true;
				if( channel->valueType != "float32" || channel->units != units ) {
					error = std::string("fire sequence channel has invalid type/units: ")+name;
					return false;
				}
				return true;
			};
			if( !requireScalar("carbon","g/m3") || !requireScalar("temperature","K") ||
				!requireScalar("condensed","g/m3") || !requireScalar("reaction","W/m3") ||
				!requireScalar("chem_CH","W/m3") || !requireScalar("chem_C2","W/m3") ||
				!requireScalar("chem_CO2","W/m3") || !requireScalar("steam","g/m3") ) return false;
			const FireSequenceChannelDescriptor* velocity = channelByName("velocity");
			if( velocity && (velocity->valueType != "vec3_float32" || velocity->units != "m/s") )
				return Fail(error,"fire sequence velocity channel has invalid type/units");
			const FireSequenceChannelDescriptor* extinction = channelByName("carbon");
			for( const char* name : {"temperature","condensed","chem_CH","chem_C2","chem_CO2","steam"} ) {
				const FireSequenceChannelDescriptor* channel = channelByName(name);
				if( channel && (channel->dimensions != extinction->dimensions ||
					channel->originMeters != extinction->originMeters ||
					channel->voxelSizeMeters != extinction->voxelSizeMeters ||
					channel->coreFaceBoundsMeters != extinction->coreFaceBoundsMeters) ) return Fail(error,
					"fire sequence renderer scalar channels do not share one exact lattice");
			}
			for( const FireSequenceChannelDescriptor& descriptor : channels_ ) {
				if( descriptor.name == "velocity" ) continue;
				for( unsigned int axis=0; axis<3u; ++axis ) {
					const double expectedMinimum = descriptor.originMeters[axis]-0.5*descriptor.voxelSizeMeters[axis];
					const double expectedMaximum = descriptor.originMeters[axis]+
						(static_cast<double>(descriptor.dimensions[axis])-0.5)*descriptor.voxelSizeMeters[axis];
					if( descriptor.coreFaceBoundsMeters[axis] != expectedMinimum ||
						descriptor.coreFaceBoundsMeters[axis+3u] != expectedMaximum ) return Fail(error,
						"fire sequence core face bounds disagree with its center lattice");
				}
			}
			if( velocity ) {
				if( velocity->voxelSizeMeters != extinction->voxelSizeMeters ||
					velocity->coreFaceBoundsMeters != extinction->coreFaceBoundsMeters ) return Fail(error,
					"fire sequence velocity core lattice differs from extinction lattice");
				for( unsigned int axis=0; axis<3u; ++axis ) {
					const double haloCellsExact = velocityHaloWidthMeters_/velocity->voxelSizeMeters[axis];
					const double haloCellsRounded = std::round(haloCellsExact);
					if( !std::isfinite(haloCellsExact) || !std::isfinite(haloCellsRounded) ||
						haloCellsExact != haloCellsRounded || haloCellsRounded < 0.0 ||
						haloCellsRounded > 0x7fffffffu ) return Fail(error,
						"fire sequence velocity halo cell count is outside the exact lattice domain");
					const std::uint64_t haloCells=static_cast<std::uint64_t>(haloCellsRounded);
					if( haloCells > (0x7fffffffu-extinction->dimensions[axis])/2u ||
						velocity->dimensions[axis] != extinction->dimensions[axis]+
							2u*haloCells ||
						velocity->originMeters[axis] != extinction->originMeters[axis]-velocityHaloWidthMeters_ )
						return Fail(error,"fire sequence velocity halo does not match its declared width");
				}
			}

			if( frameTemplate ) {
				// The frame list comes from the cache that carries this template.
				sequenceId_ = sequenceId->GetText();
				frameTemplate_ = true;
				return true;
			}
			const Value* frames = payload->Find("frames");
			if( !frames || frames->GetType() != Value::Array || frames->GetArray().empty() ) {
				return Fail(error,"fire sequence frame list is empty");
			}
			const std::size_t maximumOffset=frames->GetArray().size()-1u;
			if( maximumOffset>static_cast<std::size_t>(std::numeric_limits<std::int64_t>::max()) ||
				timeMap_.firstFrameIndex>std::numeric_limits<std::int64_t>::max()-
					static_cast<std::int64_t>(maximumOffset) ) return Fail(error,
					"fire sequence frame-index range exceeds signed 64-bit arithmetic");
			std::set<std::string> paths;
			for( std::size_t position=0; position<frames->GetArray().size(); ++position ) {
				const Value& item = frames->GetArray()[position];
				if( !ExactKeys(item,{"index","path","sha256"}) ) return Fail(error,
					"fire sequence frame descriptor is outside schema_version 1");
				FireSequenceFrameDescriptor descriptor;
				const Value* path = item.Find("path");
				const Value* digest = item.Find("sha256");
				if( !ReadSigned(item.Find("index"),descriptor.index) || !path ||
					path->GetType() != Value::Text || !digest || digest->GetType() != Value::Text ||
					!SafeRelativePath(path->GetText()) || !IsDigest(digest->GetText()) ||
					!paths.insert(path->GetText()).second || descriptor.index !=
						timeMap_.firstFrameIndex+static_cast<std::int64_t>(position) ) return Fail(error,
					"fire sequence frame indices/paths/digests are not contiguous and unique");
				descriptor.relativePath = path->GetText();
				descriptor.sha256 = digest->GetText();
				frames_.push_back(descriptor);
			}
			std::int64_t declaredFirst = 0, declaredLast = 0;
			const Value* frameCount = payload->Find("frame_count");
			if( !frameCount || frameCount->GetType() != Value::UnsignedInteger ||
				frameCount->GetIntegerArgument() != frames_.size() ||
				!ReadSigned(payload->Find("first_frame_index"),declaredFirst) ||
				!ReadSigned(payload->Find("last_frame_index"),declaredLast) ||
				declaredFirst != frames_.front().index || declaredLast != frames_.back().index ) {
				return Fail(error,"fire sequence declared frame count/range is inconsistent");
			}
			sequenceId_ = sequenceId->GetText();
			manifestDirectory_ = manifestDirectory;
			valid_ = true;
			return true;
		}

		// Maps sceneTime via t_sim = t0 + alpha*(t_scene - t_scene_0). Under
		// end_policy "error" rejects outside half-open [t0, end); under "hold"
		// clamps to [t0, end] and sets mapped.held.
		bool FireSequenceManifest::MapSceneTime( const double sceneTime,
			FireSequenceMappedTime& mapped, std::string& error ) const
		{
			mapped = FireSequenceMappedTime();
			if( !valid_ || !std::isfinite(sceneTime) ) return Fail(error,
				"fire sequence cannot map an invalid scene time");
			const double simulationTime = timeMap_.simulationTimeOrigin+
				timeMap_.sceneToSimulationScale*(sceneTime-timeMap_.sceneTimeOrigin);
			const double end = timeMap_.simulationTimeOrigin+
				static_cast<double>(frames_.size())*timeMap_.frameStepSeconds;
			if( !std::isfinite(simulationTime) || !std::isfinite(end) ) return Fail(error,
				"fire sequence mapped time overflowed");
			double evaluation = simulationTime;
			if( endPolicy_ == "error" ) {
				if( evaluation < timeMap_.simulationTimeOrigin || evaluation >= end ) return Fail(error,
					"fire sequence mapped time is outside authored support");
			} else {
				if( evaluation < timeMap_.simulationTimeOrigin ) {
					evaluation = timeMap_.simulationTimeOrigin;
					mapped.held = true;
				} else if( evaluation > end ) {
					evaluation = end;
					mapped.held = true;
				}
			}
			const double framePosition = (evaluation-timeMap_.simulationTimeOrigin)/
				timeMap_.frameStepSeconds;
			const std::size_t offset = std::min(frames_.size()-1u,
				static_cast<std::size_t>(std::max(0.0,std::floor(framePosition))));
			mapped.baseFrameIndex = frames_[offset].index;
			mapped.simulationTime = evaluation;
			mapped.baseFrameTime = timeMap_.simulationTimeOrigin+
				static_cast<double>(offset)*timeMap_.frameStepSeconds;
			mapped.advectionOffsetSeconds = evaluation-mapped.baseFrameTime;
			return true;
		}

		bool FireSequenceManifest::ReadVDBFrame( const std::int64_t frameIndex,
			FireSequencePreparedFrame* dense, Simulation::GridFrame* native, std::string& error ) const
		{

			if( !valid_ ) return Fail(error,"fire sequence manifest is invalid");
			const auto found = std::find_if(frames_.begin(),frames_.end(),
				[frameIndex](const FireSequenceFrameDescriptor& item){ return item.index == frameIndex; });
			if( found == frames_.end() ) return Fail(error,"fire sequence requested frame is absent");
			return ReadVDBPath((std::filesystem::path(manifestDirectory_)/found->relativePath).string(),
				found->sha256,frameIndex,dense,native,error);
		}

		bool FireSequenceManifest::LoadVDBFileGrid( const std::string& path, const std::string& sha256,
			Simulation::GridFrame& grid, std::string& error ) const
		{
			if( !valid_ && !frameTemplate_ ) return Fail(error,"fire sequence manifest is invalid");
			if( frameEncoding_ != "openvdb-v1" ) return Fail(error,"fire sequence frames are not OpenVDB files");
			return ReadVDBPath(path,sha256,0,nullptr,&grid,error);
		}

		// Verifies whole-file SHA-256 under a 1 GiB budget, decodes OpenVDB grids,
		// checks exact channel set/transforms/value constraints, and populates
		// dense renderer buffers and/or a sorted native Simulation::GridFrame.
		bool FireSequenceManifest::ReadVDBPath( const std::string& file, const std::string& sha256,
			const std::int64_t frameIndex, FireSequencePreparedFrame* dense, Simulation::GridFrame* native,
			std::string& error ) const
		{
#if !defined(RISE_ENABLE_OPENVDB)
			(void)file; (void)sha256; (void)frameIndex; (void)native; (void)dense;
			return Fail(error,"fire_sequence_openvdb_capability_unavailable");
#else
			if( dense ) {
				std::uint64_t remaining = (1024ull*1024ull*1024ull)/sizeof(double);
				for( const auto& channel : channels_ ) {
					const unsigned components = channel.valueType == "vec3_float32" ? 3u : 1u;
					std::uint64_t voxels;
					if( !CheckedVoxelCount(channel.dimensions,remaining/components,voxels) )
						return Fail(error,"fire sequence exceeds dense frame budget");
					remaining -= voxels*components;
				}
			}
			const std::filesystem::path path(file);
			try {
				std::ifstream input(path,std::ios::binary|std::ios::ate);
				const auto size=input.tellg();
				if( size<=0 || size>static_cast<std::streamoff>(1024ull*1024ull*1024ull) )
					return Fail(error,"fire sequence VDB is missing or exceeds byte budget");
				std::string data(static_cast<std::size_t>(size),'\0');
				input.seekg(0);
				if( !input.read(&data[0],size) || input.peek()!=std::char_traits<char>::eof() || input.bad() ||
					RISECBOR64::SHA256Hex(
					reinterpret_cast<const unsigned char*>(data.data()),data.size())!=sha256 )
					return Fail(error,"fire sequence frame whole-file digest mismatch");
				const auto grids=Simulation::DecodeVDBPreimage(data);
				std::set<std::string> fileNames;
				std::map<std::string,openvdb::GridBase::Ptr> byName;
				for( const openvdb::GridBase::Ptr& grid : *grids ) {
					if( !grid || !fileNames.insert(grid->getName()).second ) {
						return Fail(error,"fire sequence frame contains duplicate grid names");
					}
					byName[grid->getName()] = grid;
				}
				std::set<std::string> declaredNames;
				for( const FireSequenceChannelDescriptor& descriptor : channels_ )
					declaredNames.insert(descriptor.name);
				if( fileNames != declaredNames ) {
					return Fail(error,"fire sequence frame channel set differs from its manifest");
				}
				FireSequencePreparedFrame candidate;
				Simulation::GridFrame nativeCandidate;
				std::size_t nativeBudget=std::size_t(1024)*1024*1024;
				candidate.frameIndex = frameIndex;
				candidate.wholeFileSha256 = sha256;
				for( const FireSequenceChannelDescriptor& descriptor : channels_ ) {
					openvdb::GridBase::Ptr base = byName[descriptor.name];
					if( !base || !ValidateTransform(*base,descriptor,error) ) {
						return base ? false : Fail(error,"fire sequence frame lacks a declared grid");
					}
					FireSequenceDenseChannel channel;
					bool loaded = false;
					if( descriptor.valueType == "float32" ) {
						openvdb::FloatGrid::Ptr grid = openvdb::gridPtrCast<openvdb::FloatGrid>(base);
						loaded = grid && LoadScalarGrid<openvdb::FloatGrid>(grid,descriptor,
							temperatureDomainMinimumK_,temperatureDomainMaximumK_,channel,dense!=nullptr,error);
						if( loaded && native ) loaded=AppendNativeGrid(*grid,descriptor,nativeBudget,nativeCandidate,error);
					} else if( descriptor.valueType == "vec3_float32" ) {
						openvdb::Vec3fGrid::Ptr grid = openvdb::gridPtrCast<openvdb::Vec3fGrid>(base);
						loaded = grid && LoadVectorGrid(grid,descriptor,channel,dense!=nullptr,error);
						if( loaded && native ) loaded=AppendNativeGrid(*grid,descriptor,nativeBudget,nativeCandidate,error);
					}
					if( !loaded ) {
						return error.empty() ? Fail(error,
							"fire sequence grid type differs from its manifest descriptor") : false;
					}
					if( dense ) candidate.channels.emplace(descriptor.name,std::move(channel));
				}
				if( native ) {
					std::sort(nativeCandidate.channels.begin(),nativeCandidate.channels.end(),
						[](const auto& lhs,const auto& rhs){return lhs.name<rhs.name;});
					*native=std::move(nativeCandidate);
				}
				if( dense ) *dense=std::move(candidate);
				return true;
			} catch( const std::exception& exception ) {
				return Fail(error,std::string("fire sequence OpenVDB load failed: ")+exception.what());
			}
#endif
		}

		// ==================================================================
		// FireSequencePreparationController: leases and transactional swap
		// ==================================================================
		FireSequencePreparationController::RenderLease::RenderLease(
			FireSequencePreparationController& owner ) : owner_(&owner)
		{
			std::lock_guard<std::mutex> lock(owner.mutex_);
			generation_ = owner.generation_;
			preparedInputId_ = owner.preparedInputId_;
			++owner.activeRenderLeases_;
		}

		FireSequencePreparationController::RenderLease::RenderLease(
			RenderLease&& other ) noexcept : owner_(other.owner_), generation_(other.generation_),
			preparedInputId_(std::move(other.preparedInputId_))
		{
			other.owner_ = nullptr;
		}

		FireSequencePreparationController::RenderLease&
		FireSequencePreparationController::RenderLease::operator=(RenderLease&& other) noexcept
		{
			if( this == &other ) return *this;
			if( owner_ ) owner_->ReleaseLease();
			owner_ = other.owner_;
			generation_ = other.generation_;
			preparedInputId_ = std::move(other.preparedInputId_);
			other.owner_ = nullptr;
			return *this;
		}

		FireSequencePreparationController::RenderLease::~RenderLease()
		{
			if( owner_ ) owner_->ReleaseLease();
		}

		bool FireSequencePreparationController::RenderLease::StateStayedFrozen() const
		{
			if( !owner_ ) return false;
			std::lock_guard<std::mutex> lock(owner_->mutex_);
			return owner_->generation_ == generation_ &&
				owner_->preparedInputId_ == preparedInputId_;
		}

		void FireSequencePreparationController::ReleaseLease()
		{
			std::lock_guard<std::mutex> lock(mutex_);
			if( activeRenderLeases_ ) --activeRenderLeases_;
		}

		bool FireSequencePreparationController::SetFrameInstaller(
			const std::function<bool(const FireSequencePreparedFrame&)>& installer,
			const std::string& installerIdentity,
			std::string& error )
		{
			if( !installer ) return Fail(error,"fire sequence has no frame installer");
			return SetReversibleFrameInstaller([installer](const FireSequencePreparedFrame& frame,
				std::function<void()>* rollback) { return !rollback && installer(frame); },installerIdentity,error);
		}

		bool FireSequencePreparationController::SetReversibleFrameInstaller(
			const ReversibleInstaller& installer, const std::string& installerIdentity, std::string& error )
		{
			std::lock_guard<std::mutex> lock(mutex_);
			if( activeRenderLeases_ ) return Fail(error,"mutation_frozen");
			if( frame_ || generation_ != 0u || !installer || !IsDigest(installerIdentity) ) return Fail(error,
				"fire sequence frame installer must be bound before preparation");
			frameInstaller_ = installer;
			frameInstallerIdentity_ = installerIdentity;
			return true;
		}

		bool FireSequencePreparationController::SetActiveBindingIdentity(
			const std::string& bindingIdentity, std::string& error )
		{
			std::lock_guard<std::mutex> lock(mutex_);
			if( activeRenderLeases_ ) return Fail(error,"mutation_frozen");
			if( !IsDigest(bindingIdentity) ) return Fail(error,
				"fire sequence active binding identity is invalid");
			activeBindingIdentity_ = bindingIdentity;
			return true;
		}

		// Computes the canonical SHA-256 prepared-input identity (including native
		// cache generation if attached), short-circuits if already installed,
		// loads the frame outside the lock, and swaps atomically with optional
		// rollback while incrementing frame/majorant/emission-CDF generations.
		bool FireSequencePreparationController::PrepareMediaForRender(
			const FireSequenceRenderTimeSupport& support, const bool effectiveVelocityBlur,
			std::string& error, std::function<void()>* rollback )
		{
			if( !manifest_ || !manifest_->IsValid() || !std::isfinite(support.nominalSceneTime) ||
				!std::isfinite(support.shutterOpenSceneTime) ||
				!std::isfinite(support.shutterCloseSceneTime) ||
				support.shutterOpenSceneTime > support.shutterCloseSceneTime ) return Fail(error,
				"fire sequence render time support is invalid");
			FireSequenceMappedTime nominal, open, close;
			if( !manifest_->MapSceneTime(support.nominalSceneTime,nominal,error) ) return false;
			if( effectiveVelocityBlur &&
				(!manifest_->MapSceneTime(support.shutterOpenSceneTime,open,error) ||
				 !manifest_->MapSceneTime(support.shutterCloseSceneTime,close,error)) ) return false;
			using RISECBOR64::Value;
			if( frameInstallerIdentity_.empty() || activeBindingIdentity_.empty() ) return Fail(error,
				"fire sequence prepared identity inputs are incomplete");
			const auto descriptor = std::find_if(manifest_->Frames().begin(),manifest_->Frames().end(),
				[&nominal](const FireSequenceFrameDescriptor& item) {
					return item.index == nominal.baseFrameIndex;
				});
			if( descriptor == manifest_->Frames().end() ) return Fail(error,
				"fire sequence selected frame is absent from prepared identity");
			RISECBOR64::Bytes identityBytes;
			FireSequenceManifest fresh;
			const FireSequenceManifest* playback=manifest_;
			if( manifest_->IsNativeCache() ) {
				if( !manifest_->AcquirePlaybackSnapshot(nominal.baseFrameIndex,fresh,error) ) return false;
				playback=&fresh;
			}
			Value::Members identityMembers={
				{"active_binding_identity",Value::String(activeBindingIdentity_)},
				{"effective_velocity_blur",Value::Bool(effectiveVelocityBlur)},
				{"frame_index",Value::Signed(nominal.baseFrameIndex)},
				{"frame_installer_identity",Value::String(frameInstallerIdentity_)},
				{"frame_whole_file_digest",Value::String(descriptor->sha256)},
				{"nominal",Value::Float(support.nominalSceneTime)},
				{"prepared_input_schema",Value::Unsigned(1)},
				{"sequence_id",Value::String(manifest_->SequenceId())},
				{"shutter_close",Value::Float(support.shutterCloseSceneTime)},
				{"shutter_open",Value::Float(support.shutterOpenSceneTime)}
			};
			if( playback->IsNativeCache() ) identityMembers.emplace_back("native_generation",
				Value::String(playback->CoverageDigest()));
			const Value identity=Value::MapValue(identityMembers);
			if( !RISECBOR64::Encode(identity,identityBytes,&error) ) return false;
			std::string identityId = RISECBOR64::SHA256Hex(identityBytes);
			{
				std::lock_guard<std::mutex> lock(mutex_);
				if( activeRenderLeases_ ) return Fail(error,"mutation_frozen");
				if( frame_ && preparedInputId_ == identityId ) return true;
			}
			FireSequencePreparedFrame loaded;
			if( !playback->LoadFrame(nominal.baseFrameIndex,loaded,error) ) return false;
			std::shared_ptr<const FireSequencePreparedFrame> immutable(
				new FireSequencePreparedFrame(std::move(loaded)));
			std::lock_guard<std::mutex> lock(mutex_);
			if( activeRenderLeases_ ) return Fail(error,"mutation_frozen");
			// Capture all state before the medium installs its new sampling tables.
			// The caller holds the job preparation guard through commit or rollback.
			std::shared_ptr<std::function<void()>> undoMedium;
			std::function<void()> undo;
			if( rollback ) {
				undoMedium = std::make_shared<std::function<void()>>();
				undo = [this,undoMedium,oldFrame=frame_,oldId=preparedInputId_]() mutable {
					std::lock_guard<std::mutex> lock(mutex_);
					if( *undoMedium ) (*undoMedium)();
					frame_.swap(oldFrame);
					preparedInputId_.swap(oldId);
					--generation_; --majorantGeneration_; --emissionCDFGeneration_;
				};
			}
			if( frameInstaller_ && !frameInstaller_(*immutable,undoMedium.get()) ) return Fail(error,
				"fire sequence frame/majorant/emission-CDF transaction failed");
			if( rollback ) *rollback=std::move(undo);
			frame_.swap(immutable);
			preparedInputId_.swap(identityId);
			++generation_;
			++majorantGeneration_;
			++emissionCDFGeneration_;
			return true;
		}

		FireSequencePreparationController::RenderLease
		FireSequencePreparationController::AcquireRenderLease( std::string& error )
		{
			std::lock_guard<std::mutex> lock(mutex_);
			if( !frame_ || preparedInputId_.empty() ) {
				error = "fire sequence has no prepared immutable frame";
				return RenderLease();
			}
			RenderLease lease;
			lease.owner_ = this;
			lease.generation_ = generation_;
			lease.preparedInputId_ = preparedInputId_;
			++activeRenderLeases_;
			return lease;
		}

		std::shared_ptr<const FireSequencePreparedFrame>
		FireSequencePreparationController::PreparedFrame() const
		{
			std::lock_guard<std::mutex> lock(mutex_);
			return frame_;
		}

		std::string FireSequencePreparationController::PreparedInputId() const
		{
			std::lock_guard<std::mutex> lock(mutex_);
			return preparedInputId_;
		}

		std::uint64_t FireSequencePreparationController::Generation() const
		{
			std::lock_guard<std::mutex> lock(mutex_);
			return generation_;
		}

		std::uint64_t FireSequencePreparationController::MajorantGeneration() const
		{
			std::lock_guard<std::mutex> lock(mutex_);
			return majorantGeneration_;
		}

		std::uint64_t FireSequencePreparationController::EmissionCDFGeneration() const
		{
			std::lock_guard<std::mutex> lock(mutex_);
			return emissionCDFGeneration_;
		}

		bool FireSequencePreparationController::HasActiveRenderLease() const
		{
			std::lock_guard<std::mutex> lock(mutex_);
			return activeRenderLeases_ != 0u;
		}

		std::array<std::array<double,2>,3> FireSequenceManifest::PremixedChemIntervalsNM()
		{
			return {{
				{{ 380.0, 460.0 }},
				{{ 450.0, 620.0 }},
				{{ 380.0, 600.0 }}
			}};
		}

		std::array<FireSequenceChemBandSPD,3> FireSequenceManifest::BuildPremixedChemBandSPDs()
		{
			auto normalizeSpd = []( FireSequenceChemBandSPD& spd ) {
				double area = 0.0;
				for( std::size_t i = 0; i + 1u < spd.wavelengthsNM.size(); ++i ) {
					const double d = spd.wavelengthsNM[i + 1u] - spd.wavelengthsNM[i];
					area += 0.5 * d * ( spd.weights[i] + spd.weights[i + 1u] );
				}
				if( area > 0.0 ) {
					for( double& w : spd.weights ) w /= area;
				}
			};
			auto asymPeak = []( double wl, double center, double sigBlue, double sigRed, double amp ) {
				const double d = wl - center;
				const double sig = ( d < 0.0 ) ? sigBlue : sigRed;
				return amp * std::exp( -0.5 * ( d / sig ) * ( d / sig ) );
			};

			std::array<FireSequenceChemBandSPD,3> out;

			// Band 0: CH* (A2Delta-X2Pi at 431.4 nm + B2Sigma-X2Pi at 388.9 nm) on [380, 460] nm
			for( int wl = 380; wl <= 460; ++wl ) {
				const double l = static_cast<double>( wl );
				const double val =
					asymPeak( l, 431.4, 3.2, 1.4, 1.00 ) +
					asymPeak( l, 438.5, 2.5, 1.8, 0.14 ) +
					asymPeak( l, 388.9, 2.8, 2.0, 0.16 );
				out[0].wavelengthsNM.push_back( l );
				out[0].weights.push_back( val );
			}
			normalizeSpd( out[0] );

			// Band 1: C2* Swan (d3Pi_g - a3Pi_u: 473.7, 516.5, 563.5, 619.1 nm) on [450, 620] nm
			for( int wl = 450; wl <= 620; ++wl ) {
				const double l = static_cast<double>( wl );
				const double val =
					asymPeak( l, 473.7, 4.0, 1.4, 0.45 ) +
					asymPeak( l, 516.5, 3.8, 1.3, 1.00 ) +
					asymPeak( l, 512.9, 2.5, 1.2, 0.18 ) +
					asymPeak( l, 563.5, 5.0, 1.5, 0.48 ) +
					asymPeak( l, 558.5, 3.0, 1.2, 0.14 ) +
					asymPeak( l, 619.1, 4.0, 1.4, 0.08 );
				out[1].wavelengthsNM.push_back( l );
				out[1].weights.push_back( val );
			}
			normalizeSpd( out[1] );

			// Band 2: CO2* visible broadband continuum on [380, 600] nm
			for( int wl = 380; wl <= 600; wl += 2 ) {
				const double l = static_cast<double>( wl );
				const double d = ( l - 425.0 ) / 95.0;
				const double taper = ( l > 560.0 ) ? std::max( 0.0, ( 600.0 - l ) / 40.0 ) : 1.0;
				const double val = std::exp( -0.5 * d * d ) * taper;
				out[2].wavelengthsNM.push_back( l );
				out[2].weights.push_back( val );
			}
			normalizeSpd( out[2] );

			return out;
		}

		bool FireSequenceManifest::BuildPremixedChemRecordV1( RISECBOR64::Bytes& outBytes, std::string& error )
		{
			const auto intervals = PremixedChemIntervalsNM();
			const auto spds = BuildPremixedChemBandSPDs();
			static const char* names[3] = { "CH", "C2", "CO2" };
			Value::Values bands;
			for( unsigned int b = 0u; b < 3u; ++b ) {
				Value::Values wls, wts;
				wls.reserve( spds[b].wavelengthsNM.size() );
				wts.reserve( spds[b].weights.size() );
				for( std::size_t k = 0; k < spds[b].wavelengthsNM.size(); ++k ) {
					wls.push_back( Value::Float( spds[b].wavelengthsNM[k] ) );
					wts.push_back( Value::Float( spds[b].weights[k] ) );
				}
				bands.push_back( Value::MapValue({
					{ "band", Value::String( names[b] ) },
					{ "normalization_interval_nm", Value::ArrayValue({ Value::Float( intervals[b][0] ), Value::Float( intervals[b][1] ) }) },
					{ "normalization_rule", Value::String( "trapezoid_1nm_then_divide_once" ) },
					{ "spd_shape", Value::String( "piecewise_linear_spd" ) },
					{ "wavelengths_nm", Value::ArrayValue( std::move( wls ) ) },
					{ "weights", Value::ArrayValue( std::move( wts ) ) }
				}) );
			}
			const Value record = Value::MapValue({
				{ "absolute_calibration", Value::String( "input_absolute_band_power_W_per_m3" ) },
				{ "bands", Value::ArrayValue( std::move( bands ) ) },
				{ "exact_chem_quadrature", Value::Bool( true ) },
				{ "provenance", Value::String( "Lai et al. (2025) Fuel 393:135057 + Slack-Grillo (1985) visible [380,600] nm preview_only" ) },
				{ "record_class", Value::String( "PREVIEW_ONLY" ) },
				{ "record_kind", Value::String( FirePremixedChemRecordKind ) },
				{ "schema_version", Value::Unsigned( 1u ) },
				{ "state_domain", Value::String( "finite_nonnegative_absolute_channel_values" ) },
				{ "wavelength_unit", Value::String( "nm" ) }
			});
			return RISECBOR64::Encode( record, outBytes, &error );
		}
	}
}
