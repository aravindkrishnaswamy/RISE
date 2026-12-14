// Differential check for captured legacy frames and their native conversion.
#include "../src/Library/Utilities/FireSequence.h"
#include "../src/Library/Utilities/FireSequenceCache.h"
#include "../src/Library/Simulation/SimulationCache.h"
#include "../src/Library/Simulation/Fire/FireRunHostMemory.h"
#include "../src/Library/Simulation/SimulationGrid.h"
#include "../src/Library/Simulation/Fire/FireRunFrames.h"
#include "../src/Library/Utilities/FireSimulationRecords.h"
#include "../src/Library/Utilities/FireCase.h"
#include "../src/Library/RISE_API.h"
#include "../src/Library/Interfaces/FireMediumV2Options.h"
#include "../src/Library/Interfaces/IJob.h"
#include "../src/Library/Interfaces/ILogPriv.h"
#include "../src/Library/Interfaces/ILogPrinter.h"
#include "../src/Library/Utilities/Reference.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <set>

namespace {
using namespace RISE;
using namespace RISE::Implementation;
namespace fs=std::filesystem;

bool CheckFrame(const FireSequenceManifest& original,const FireSequenceManifest& native,
	std::int64_t index,std::size_t& compared,std::string& error)
{
	FireSequencePreparedFrame a,b;
	if(!original.LoadFrame(index,a,error) || !native.LoadFrame(index,b,error)) return false;
	if(!b.available || a.channels.size()!=b.channels.size() || a.frameIndex!=b.frameIndex ||
		a.wholeFileSha256!=b.wholeFileSha256){error="frame identity mismatch";return false;}
	for(const auto& item:a.channels){
		const auto found=b.channels.find(item.first);
		if(found==b.channels.end()){error="missing channel "+item.first;return false;}
		const auto& x=item.second; const auto& y=found->second;
		if(x.name!=y.name || x.vectorValues!=y.vectorValues || x.dimensions!=y.dimensions ||
			x.minimum!=y.minimum || x.maximum!=y.maximum || x.values.size()!=y.values.size() ||
			std::memcmp(x.values.data(),y.values.data(),x.values.size()*sizeof(double))!=0){
			error="channel bit mismatch at "+std::to_string(index)+"/"+item.first;
			return false;
		}
		compared+=x.values.size();
	}
	return true;
}

bool CheckPrepareRollback(const FireSequenceManifest& manifest,std::int64_t first,std::int64_t next,
	std::string& error)
{
	FireSequencePreparationController controller(manifest);
	std::int64_t installed=-1;
	if(!controller.SetReversibleFrameInstaller([&](const FireSequencePreparedFrame& candidate,
		std::function<void()>* rollback) {
		if(rollback) *rollback=[&,old=installed] { installed=old; };
		installed=candidate.frameIndex;
		return true;
	},std::string(64,'b'),error) || !controller.SetActiveBindingIdentity(std::string(64,'c'),error)) return false;
	const auto& map=manifest.TimeMap();
	auto support=[&](std::int64_t ordinal) {
		const double t=map.sceneTimeOrigin+(double(ordinal-map.firstFrameIndex)+0.25)*map.frameStepSeconds/map.sceneToSimulationScale;
		return FireSequenceRenderTimeSupport{t,t,t};
	};
	if(!controller.PrepareMediaForRender(support(first),false,error) || installed!=first) return false;
	const auto previous=controller.PreparedFrame();
	const auto identity=controller.PreparedInputId();
	const auto generation=controller.Generation();
	std::function<void()> rollback;
	if(!controller.PrepareMediaForRender(support(next),false,error,&rollback) || !rollback || installed!=next) return false;
	rollback();
	if(controller.PreparedFrame()!=previous || controller.PreparedInputId()!=identity || installed!=first ||
		controller.Generation()!=generation || controller.MajorantGeneration()!=generation ||
		controller.EmissionCDFGeneration()!=generation) {
		error="rollback changed prepared identity, installed frame or generation";
		return false;
	}
	return true;
}

bool CheckHistorical(const char* source,const fs::path& output,int count,char** selected,std::string& error)
{
	if(fs::exists(output)){error="comparison needs a fresh cache directory";return false;}
	std::ifstream file(source,std::ios::binary);
	if(!file){error="cannot read source envelope";return false;}
	RISECBOR64::Bytes envelope((std::istreambuf_iterator<char>(file)),{});
	FireSequenceManifest original;
	if(!original.LoadCanonicalEnvelope(envelope,fs::path(source).parent_path().string(),error)) return false;
	std::set<std::int64_t> indices;
	for(int i=0;i<count;++i) indices.insert(std::stoll(selected[i]));
	if(indices.empty()) for(const auto& f:original.Frames()) indices.insert(f.index);
	std::size_t compared=0;
	for(auto index:indices){
		if(!ImportFireSequenceCache(source,output.string(),error,index)) return false;
		FireSequenceManifest native;
		if(!native.LoadPlaybackFile((output/"manifest.cbor").string(),error) ||
			!CheckFrame(original,native,index,compared,error)) return false;
		if(native.SequenceId()!=original.SequenceId() || native.CaseRecordId()!=original.CaseRecordId() ||
			native.OpticalRecord()!=original.OpticalRecord()){error="physical record identity mismatch";return false;}
	}
	if(indices.size()>1){
		FireSequenceManifest native;
		if(!native.LoadPlaybackFile((output/"manifest.cbor").string(),error) ||
			!CheckPrepareRollback(native,*indices.begin(),*indices.rbegin(),error)) return false;
	}
	std::cout<<"Verified "<<indices.size()<<" frames, "<<compared<<" scalar components bit-for-bit\n";
	return true;
}

bool CheckMissingRecords(std::string& error)
{
	const auto directory=fs::temp_directory_path()/("rise_fire_cache_admission_"+
		std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
	if(!fs::create_directory(directory)){error="could not allocate test directory";return false;}
	struct Cleanup {
		fs::path directory;
		~Cleanup(){std::error_code ignored;fs::remove_all(directory,ignored);}
	} cleanup{directory};
	Simulation::CacheDescription description;
	description.key=std::string(64,'1'); description.epoch=std::string(64,'2');
	description.producer="rise.fire.vdb-import"; description.producerVersion="1";
	description.outputs={{"volume","grid.v1",{{"carbon","g/m3","float32"}}}};
	description.fidelity="predictive"; description.evidence={std::string(64,'a')};
	Simulation::CacheWriter writer;
	if(!writer.Begin(directory,description,"",false,4*1024*1024,error) || !writer.Seal(error))
		return false;
	FireSequenceManifest fire;
	if(fire.LoadPlaybackFile((directory/"manifest.cbor").string(),error) || fire.IsValid()){
		error="fire playback accepted a predictive label without physical records";return false;
	}
	std::cout<<"Rejected a sealed predictive-labelled cache with missing source records\n";
	return true;
}

// Solver version 6 (docs/SIMULATION_SOLVER_CONTRACT.md, "Fire solver version 6"): a cache
// written by fire.methane versions 1 to 5 passes playback's version gate (it is stale for baking
// only, through the key); any other version is refused there.  The fixture has
// no frame template, so an admitted version stops at the physical-record check, after the gate.
bool CheckSolverCacheVersions(std::string& error)
{
	const std::string versions[]={"1","2","3","4","5","6",Implementation::FireMethaneSolverVersion,"0","7"};
	for(const std::string& v:versions){
		const bool playable=v=="1"||v=="2"||v=="3"||v=="4"||v=="5"||v=="6";
		if(Implementation::FireMethaneSolverCacheVersionPlayable(v)!=playable){
			error="fire solver cache version "+v+" has the wrong playability";return false;
		}
		const auto directory=fs::temp_directory_path()/("rise_fire_solver_cache_version_"+v+"_"+
			std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
		if(!fs::create_directory(directory)){error="could not allocate test directory";return false;}
		struct Cleanup {
			fs::path directory;
			~Cleanup(){std::error_code ignored;fs::remove_all(directory,ignored);}
		} cleanup{directory};
		Simulation::CacheDescription description;
		description.key=std::string(64,'1'); description.epoch=std::string(64,'2');
		description.producer=Implementation::FireMethaneSolverId; description.producerVersion=v;
		description.outputs={{"volume","grid.v1",{{"carbon","g/m3","float32"}}}};
		description.fidelity="preview";
		Simulation::CacheWriter writer;
		if(!writer.Begin(directory,description,"",false,4*1024*1024,error) || !writer.Seal(error))
			return false;
		FireSequenceManifest fire;
		std::string why;
		if(fire.LoadPlaybackFile((directory/"manifest.cbor").string(),why) || fire.IsValid()){
			error="fire playback accepted a solver cache without a frame template";return false;
		}
		const bool gated=why.find("unsupported fire solver cache version")!=std::string::npos;
		if(gated==playable){
			error="fire solver cache version "+v+(playable?" was refused by the version gate: ":
				" passed the version gate: ")+why;
			return false;
		}
	}
	std::cout<<"Fire solver caches of versions 1 to 6 pass playback's version gate; 0 and 7 are refused\n";
	return true;
}

// ------------------------------------------------------------------
// Fire solver caches (fire.methane): host fidelity ceiling, the native
// predictive preflight and sequence schema_version 3 (grid.v1 + steam).
// The fixtures are written here; no solver runs.
// ------------------------------------------------------------------
using V=RISECBOR64::Value;
using Bytes=RISECBOR64::Bytes;

struct TempDirectory {
	fs::path path;
	explicit TempDirectory(const std::string& stem)
		: path(fs::temp_directory_path()/(stem+"_"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()))) {}
	~TempDirectory(){std::error_code ignored;fs::remove_all(path,ignored);}
};

V Replace(const V& map,const std::string& key,const V& value)
{
	V::Members members;
	bool found=false;
	for(const auto& m:map.GetMap()){
		if(m.first==key){members.emplace_back(key,value);found=true;}
		else members.push_back(m);
	}
	if(!found) members.emplace_back(key,value);
	return V::MapValue(members);
}

// What a fixture template changes relative to the solver's schema_version 1 record.
struct TemplateEdit {
	std::uint64_t schema=1u;
	const char* encoding=nullptr;          // default: the schema's own encoding
	bool steam=false;
	const char* steamUnits="g/m3";
	const char* steamSemantics="frozen_material_advection";
	double steamBackground=0.0;
	bool keepFrames=false;                 // a sealed frame list instead of a template
	double domainMinimumK=0.0;             // nonzero: replaces the declared domain's minimum
	double domainMaximumK=0.0;             // nonzero: replaces the declared domain's maximum
	// Phase 3: the V2 manifest shape -- "fuel_record" stays the case's V1 fuel record and
	// "fuel_record_v2" adds its V2 counterpart, with the V2 gas phase, V2 transport and an
	// aerosol record on the V2 fuel -- and the aerosol record's water_mist_phase.
	bool v2=false;
	bool waterMist=false;
	const char* mistSpecies="H2O(l)";
	const char* mistPhase="aerosol_liquid";
	double temperatureBackgroundK=0.0;     // nonzero: replaces the temperature channel background
	bool v2InV1Slot=false;                 // a V2 fuel record in "fuel_record" (a V1 cache embedding V2 records)
	const char* v2Fuel="methane";          // the V2 counterpart's fuel ("propane": not the V1 fuel's counterpart)
};

// Applies the V2 edits and re-derives the case record (on the V1 fuel record) over the new
// record IDs (FireCase::BuildMethaneV1); a V2 record in the V1 slot keeps the V1 case.
bool ApplyV2Records(V& payload,const TemplateEdit& edit,std::string& error)
{
	if(!edit.v2 && !edit.waterMist && !edit.v2InV1Slot) return true;
	const auto& fuelV1=FireSimulationMethaneRecord::PhysicalV1();
	const FireSimulationMethaneRecord* fuelV2=FireSimulationMethaneRecord::FindPhysicalFuelV2ById(edit.v2Fuel);
	if(!fuelV2){error="fixture: no V2 fuel record";return false;}
	FireCase::RecordV1 original;
	if(!FireCase::ValidateMethaneEnvelopeV1(payload.Find("case_record")->GetBytes(),fuelV1,original,error)){
		error="fixture case: "+error;return false;
	}
	const auto put=[&](const char* record,const char* id,const Bytes& bytes){
		payload=Replace(payload,record,V::BytesValue(bytes));
		payload=Replace(payload,id,V::String(RISECBOR64::SHA256Hex(bytes)));
	};
	const FireSimulationMethaneRecord& thermoFuel=edit.v2 || edit.v2InV1Slot ? *fuelV2 : fuelV1;
	if(edit.v2InV1Slot) put("fuel_record","fuel_record_id",fuelV2->RecordBytes());
	if(edit.v2){
		put("fuel_record_v2","fuel_record_v2_id",fuelV2->RecordBytes());
		put("gas_thermochemistry_record","gas_thermochemistry_record_id",
			FireSimulationPhaseThermochemistryRecordV2::GasV2(fuelV2->FuelId()).RecordBytes());
		put("transport_closure_record","transport_closure_record_id",
			FireSimulationTransportRecord::ForFuel(*fuelV2).RecordBytes());
	}
	V aerosol;
	if(!RISECBOR64::DecodeCanonical(payload.Find("aerosol_thermochemistry_record")->GetBytes(),aerosol,&error)) return false;
	V carbon=*aerosol.Find("carbon_phase");
	carbon=Replace(carbon,"source_fuel_record_id",V::String(thermoFuel.RecordId()));
	carbon=Replace(carbon,"common_T_ref_K",V::Float(thermoFuel.ReferenceTemperatureK()));
	aerosol=Replace(aerosol,"carbon_phase",carbon);
	aerosol=Replace(aerosol,"temperature_domain_K",V::ArrayValue({V::Float(thermoFuel.TemperatureMinK()),V::Float(thermoFuel.TemperatureMaxK())}));
	if(edit.waterMist) aerosol=Replace(aerosol,"water_mist_phase",V::MapValue({
		{"common_T_ref_K",V::Float(thermoFuel.ReferenceTemperatureK())},{"interpolation",V::String("nasa9_piecewise_cp_hs")},
		{"phase",V::String(edit.mistPhase)},{"source_fuel_record_id",V::String(thermoFuel.RecordId())},
		{"species_id",V::String(edit.mistSpecies)}}));
	Bytes aerosolBytes;
	if(!RISECBOR64::Encode(aerosol,aerosolBytes,&error)) return false;
	put("aerosol_thermochemistry_record","aerosol_thermochemistry_record_id",aerosolBytes);
	if(edit.v2InV1Slot) return true;
	std::vector<std::string> references;
	for(const char* id:{"aerosol_thermochemistry_record_id","chem_record_id","fuel_record_id","gas_opacity_record_id",
		"gas_thermochemistry_record_id","optical_record_id","transport_closure_record_id","fuel_record_v2_id"})
		if(const V* found=payload.Find(id)) references.push_back(found->GetText());
	std::sort(references.begin(),references.end());
	references.erase(std::unique(references.begin(),references.end()),references.end());
	FireCase::RecordV1 rebuilt;
	if(!FireCase::BuildMethaneV1(original.authored,fuelV1,references,rebuilt,error)){error="fixture case: "+error;return false;}
	payload=Replace(payload,"case_record",V::BytesValue(rebuilt.envelopeBytes));
	payload=Replace(payload,"case_record_id",V::String(rebuilt.caseRecordId));
	payload=Replace(payload,"qdot_ref_W",V::Float(rebuilt.derived.referenceHeatReleaseRateW));
	return true;
}

// The schema 3 state domain of the fixture records: fuel, gas and aerosol thermochemistry
// intersect (the aerosol record carries the fuel's domain).  Today [300, 5000] K, while the
// solver's schema 1 record declares [300, 2500] K (transport and opacity included).
std::array<double,2> StateDomainK()
{
	const auto& fuel=FireSimulationMethaneRecord::PhysicalV1();
	const auto& gas=FireSimulationThermochemistryRecord::OpenSubsetV1();
	return {{std::max(fuel.TemperatureMinK(),gas.TemperatureMinK()),std::min(fuel.TemperatureMaxK(),gas.TemperatureMaxK())}};
}

// A sequence record from the solver's own manifest writer (FireRun::ManifestBytes):
// predictive_qualified with the analytic optics, preview_only with production optics.
bool Template(bool predictive,const TemplateEdit& edit,Bytes& envelope,std::string& error)
{
	const Bytes sealed=FireRun::ManifestBytes(std::string(64,'4'),std::string(64,'5'),"hold",!predictive);
	V root;
	if(sealed.empty() || !RISECBOR64::DecodeCanonical(sealed,root,&error)){error="fixture manifest: "+error;return false;}
	V payload=*root.Find("payload");
	V::Members members;
	for(const auto& m:payload.GetMap())
		if(edit.keepFrames || (m.first!="frames" && m.first!="frame_count" && m.first!="first_frame_index" &&
			m.first!="last_frame_index")) members.push_back(m);
	payload=V::MapValue(members);
	if(!ApplyV2Records(payload,edit,error)) return false;
	payload=Replace(payload,"schema_version",V::Unsigned(edit.schema));
	payload=Replace(payload,"frame_encoding",V::String(edit.encoding ? edit.encoding : edit.schema==3u ? "grid.v1" : "openvdb-v1"));
	{
		// Schema 3 declares the fuel/gas/aerosol state domain unless the edit overrides it.
		const auto& declared=payload.Find("temperature_domain_K")->GetArray();
		std::array<double,2> domain={{declared[0].GetFloat(),declared[1].GetFloat()}};
		if(edit.schema==3u) domain=edit.v2 ? std::array<double,2>{{
			FireSimulationMethaneRecord::PhysicalMethaneV2().TemperatureMinK(),
			FireSimulationMethaneRecord::PhysicalMethaneV2().TemperatureMaxK()}} : StateDomainK();
		if(edit.domainMinimumK>0.0) domain[0]=edit.domainMinimumK;
		if(edit.domainMaximumK>0.0) domain[1]=edit.domainMaximumK;
		payload=Replace(payload,"temperature_domain_K",V::ArrayValue({V::Float(domain[0]),V::Float(domain[1])}));
	}
	if(edit.steam){
		V::Values channels=payload.Find("channels")->GetArray();
		V steam;
		for(const auto& c:channels) if(c.Find("name")->GetText()=="carbon") steam=c;
		steam=Replace(steam,"name",V::String("steam"));
		steam=Replace(steam,"units",V::String(edit.steamUnits));
		steam=Replace(steam,"temporal_semantics",V::String(edit.steamSemantics));
		steam=Replace(steam,"background_value",V::ArrayValue({V::Float(edit.steamBackground)}));
		channels.push_back(steam);
		payload=Replace(payload,"channels",V::ArrayValue(channels));
	}
	if(edit.temperatureBackgroundK>0.0){
		V::Values channels;
		for(const auto& c:payload.Find("channels")->GetArray())
			channels.push_back(c.Find("name")->GetText()=="temperature" ?
				Replace(c,"background_value",V::ArrayValue({V::Float(edit.temperatureBackgroundK)})) : c);
		payload=Replace(payload,"channels",V::ArrayValue(channels));
	}
	Bytes payloadBytes;
	return RISECBOR64::Encode(payload,payloadBytes,&error) &&
		RISECBOR64::Encode(V::MapValue({{"payload",payload},{"sequence_id",V::String(RISECBOR64::SHA256Hex(payloadBytes))}}),
			envelope,&error);
}

std::uint32_t Bits(float value){std::uint32_t bits;std::memcpy(&bits,&value,sizeof(bits));return bits;}

// One grid.v1 frame of the template's channels: background everywhere, plus one dense
// block of the given value in each scalar channel named in `fills`.
bool Frame(const FireSequenceManifest& record,const std::map<std::string,float>& fills,Bytes& bytes,
	std::string& error)
{
	Simulation::GridFrame frame;
	for(const auto& d:record.Channels()){
		Simulation::GridChannel c;
		c.name=d.name; c.units=d.units;
		c.components=static_cast<std::uint8_t>(d.background.size());
		for(unsigned r=0;r<3;++r){
			c.dimensions[r]=static_cast<std::uint32_t>(d.dimensions[r]);
			c.indexToWorld[4*r+r]=d.voxelSizeMeters[r];
			c.indexToWorld[4*r+3]=d.originMeters[r];
			c.background[r]=r<d.background.size() ? Bits(static_cast<float>(d.background[r])) : 0u;
		}
		const auto fill=fills.find(d.name);
		if(fill!=fills.end() && c.components==1){
			Simulation::GridBlock b;
			b.dimensions={{c.dimensions[0],c.dimensions[1],c.dimensions[2]}};
			const std::size_t cells=std::size_t(b.dimensions[0])*b.dimensions[1]*b.dimensions[2];
			b.active.assign((cells+7)/8,0xffu);
			b.values.assign(cells,Bits(fill->second));
			c.blocks.push_back(b);
		}
		frame.channels.push_back(c);
	}
	std::sort(frame.channels.begin(),frame.channels.end(),
		[](const Simulation::GridChannel& a,const Simulation::GridChannel& b){return a.name<b.name;});
	return Simulation::EncodeGrid(frame,64u<<20,bytes,error);
}

struct SolverCache {
	bool predictive=true;                  // the template's qualification
	TemplateEdit edit;
	std::string fidelity="predictive";     // the host's cache description
	std::string version=Implementation::FireMethaneSolverVersion;
	bool extraOutput=false;                // a second ("bed") output beside "volume"
	bool volumeOutput=true;                // declare the "volume" output at all
	std::string volumeType="grid.v1";      // the "volume" output's declared type
	bool seal=true;
	unsigned frames=2;                     // frames written of the two the template declares
	float carbon=0.5f, steam=0.25f;
	std::string epoch=std::string(64,'2');
	// Write the template even though the reader refuses it (its lattice and time map come
	// from the same template with V1 records): a cache the reader must refuse on open.
	bool refusedTemplate=false;
};

bool WriteSolverCache(const fs::path& directory,const SolverCache& spec,std::string& error,
	const std::string& parent=std::string())
{
	Bytes envelope;
	FireSequenceManifest record;
	if(!Template(spec.predictive,spec.edit,envelope,error)){error="fixture template: "+error;return false;}
	if(!record.LoadFrameTemplate(envelope,error)){
		Bytes v1Envelope;
		TemplateEdit v1=spec.edit; v1.v2=false; v1.waterMist=false; v1.v2InV1Slot=false;
		if(!spec.refusedTemplate || !Template(spec.predictive,v1,v1Envelope,error) ||
			!record.LoadFrameTemplate(v1Envelope,error)){
			error="fixture template: "+error;return false;
		}
	}
	const auto& map=record.TimeMap();
	Simulation::CacheDescription d;
	d.key=std::string(64,'1'); d.epoch=spec.epoch;
	d.producer=Implementation::FireMethaneSolverId; d.producerVersion=spec.version;
	d.firstIndex=map.firstFrameIndex; d.count=2; d.startTime=map.simulationTimeOrigin; d.interval=map.frameStepSeconds;
	d.sceneOrigin=map.sceneTimeOrigin; d.timeScale=map.sceneToSimulationScale; d.hold=record.EndPolicy()=="hold";
	Simulation::CacheOutput volume{"volume",spec.volumeType,{}};
	for(const auto& c:record.Channels()) volume.channels.push_back({c.name,c.units,c.valueType});
	if(spec.extraOutput) d.outputs.push_back({"bed","grid.v1",{{"temperature","K","float32"}}});
	if(spec.volumeOutput) d.outputs.push_back(volume);
	d.fidelity=spec.fidelity;
	if(spec.fidelity=="predictive") d.evidence={std::string(64,'e')};
	d.physicalRecords=envelope;
	Simulation::CacheWriter writer;
	if(!writer.Begin(directory,d,parent,false,64u<<20,error)) return false;
	const bool v2=Implementation::FireMethaneSolverVersionUsesReceiptV2(spec.version);
	for(unsigned k=0;k<spec.frames;++k){
		const std::int64_t index=map.firstFrameIndex+static_cast<std::int64_t>(k);
		const double time=map.simulationTimeOrigin+k*map.frameStepSeconds;
		Bytes payload,receipt;
		std::map<std::string,float> fills={{"carbon",spec.carbon}};
		if(spec.edit.steam) fills["steam"]=spec.steam;
		if(!Frame(record,fills,payload,error)) return false;
		if(!RISECBOR64::Encode(v2 ? V::MapValue({{"accepted_step",V::Unsigned(k)},
				{"format",V::String(Implementation::FireMethaneFrameReceiptFormatV2)},
				{"grid_sha256",V::String(RISECBOR64::SHA256Hex(payload))}}) :
			V::MapValue({{"format",V::String(Implementation::FireMethaneFrameReceiptFormat)},
				{"legacy_sha256",V::String(std::string(64,'7'))}}),receipt,&error) ||
			!writer.Append(index,"volume",time,payload,error,receipt)) return false;
		if(spec.extraOutput){
			Bytes bed;
			Simulation::GridFrame g;
			Simulation::GridChannel c;
			c.name="temperature"; c.units="K"; c.dimensions={{2,2,1}}; c.background={{Bits(300.0f),0,0}};
			g.channels.push_back(c);
			if(!Simulation::EncodeGrid(g,1u<<20,bed,error) ||
				!writer.Append(index,"bed",time,bed,error,Bytes{0xa0})) return false;   // an opaque, non-fire receipt
		}
	}
	return !spec.seal || spec.frames<2 || writer.Seal(error);
}

// Runs `body` on a fresh cache written from `spec`; reports `what` on failure.
template<class Body>
bool WithSolverCache(const SolverCache& spec,const char* what,Body body,std::string& error)
{
	TempDirectory directory("rise_fire_solver_cache");
	if(!WriteSolverCache(directory.path,spec,error)){error=std::string(what)+": fixture: "+error;return false;}
	FireSequenceManifest fire;
	std::string why;
	const bool loaded=fire.LoadPlaybackFile((directory.path/"manifest.cbor").string(),why);
	if(!body(directory.path,fire,loaded,why)){
		error=std::string(what)+(why.empty() ? std::string() : " ("+why+")");
		return false;
	}
	return true;
}

bool Contains(const std::string& text,const char* part){return text.find(part)!=std::string::npos;}

// AttachSolverCache: the cache description's fidelity is the ceiling, the "volume"
// output is found among others, and non-volume entries do not need fire receipts.
bool CheckSolverCacheFidelityCeiling(std::string& error)
{
	SolverCache predictive;
	if(!WithSolverCache(predictive,"frame admission follows the current host memory budget",
		[](const fs::path&,FireSequenceManifest& f,bool loaded,std::string& why){
			if(!loaded) return false;
			FireSequencePreparedFrame frame;
			auto& physical=FireRunHostMemory::Overrides().physicalBytes;
			const auto original=physical.exchange(128);
			const bool refused=!f.LoadFrame(4,frame,why);
			physical.store(original);
			why.clear();
			return refused && f.LoadFrame(4,frame,why) && frame.available;
		},error)) return false;
	if(!WithSolverCache(predictive,"a predictive cache of a qualified record attaches predictive",
		[](const fs::path&,FireSequenceManifest& f,bool loaded,std::string& why){
			return loaded && f.IsNativeCache() && f.IsComplete() && f.SourceQualification()=="predictive_qualified" &&
				f.SchemaVersion()==1u && f.FrameEncoding()=="openvdb-v1" && why.empty();
		},error)) return false;
	SolverCache preview=predictive; preview.fidelity="preview";
	if(!WithSolverCache(preview,"a preview cache downgrades a qualified record to preview_only",
		[](const fs::path&,FireSequenceManifest& f,bool loaded,std::string& why){
			if(!loaded || f.SourceQualification()!="preview_only") return false;
			FireSequencePreparedFrame frame;
			if(!f.LoadFrame(4,frame,why) || !frame.available || frame.channels.at("carbon").maximum!=0.5) return false;
			return !f.PreflightPredictive(why) && Contains(why,"unqualified");
		},error)) return false;
	SolverCache unqualified=predictive; unqualified.predictive=false;
	if(!WithSolverCache(unqualified,"a predictive cache of a preview_only record is refused",
		[](const fs::path&,FireSequenceManifest& f,bool loaded,std::string& why){
			return !loaded && !f.IsValid() && Contains(why,"lacks a predictive-qualified record");
		},error)) return false;
	SolverCache previewRecord=unqualified; previewRecord.fidelity="preview";
	if(!WithSolverCache(previewRecord,"a preview cache of a preview_only record still plays (fire.methane today)",
		[](const fs::path&,FireSequenceManifest& f,bool loaded,std::string&){
			return loaded && f.SourceQualification()=="preview_only";
		},error)) return false;
	SolverCache extra=predictive; extra.extraOutput=true;
	if(!WithSolverCache(extra,"the volume output is located among other outputs",
		[](const fs::path&,FireSequenceManifest& f,bool loaded,std::string& why){
			FireSequencePreparedFrame frame;
			return loaded && f.Frames().size()==2u && f.LoadFrame(5,frame,why) && frame.available &&
				f.PreflightPredictive(why);
		},error)) return false;
	SolverCache legacy=predictive; legacy.version="5";
	if(!WithSolverCache(legacy,"a version 5 cache keeps its frame.v1 receipts",
		[](const fs::path&,FireSequenceManifest& f,bool loaded,std::string&){
			return loaded && f.Frames().front().sha256==std::string(64,'7');
		},error)) return false;
	// The medium's frames are the "volume" grid.v1 output: without it, or with another
	// type, the description no longer matches the record.  (No frames are written.)
	SolverCache noVolume=predictive; noVolume.volumeOutput=false; noVolume.extraOutput=true;
	noVolume.frames=0; noVolume.seal=false;
	if(!WithSolverCache(noVolume,"a solver cache without a volume output is refused",
		[](const fs::path&,FireSequenceManifest& f,bool loaded,std::string& why){
			return !loaded && !f.IsValid() && Contains(why,"description differs from its physical record");
		},error)) return false;
	SolverCache wrongType=predictive; wrongType.volumeType="field.v1"; wrongType.frames=0; wrongType.seal=false;
	if(!WithSolverCache(wrongType,"a solver cache whose volume output is not grid.v1 is refused",
		[](const fs::path&,FireSequenceManifest& f,bool loaded,std::string& why){
			return !loaded && !f.IsValid() && Contains(why,"description differs from its physical record");
		},error)) return false;
	std::cout<<"Fire solver caches: host fidelity is the ceiling (predictive needs a qualified record and evidence; "
		"preview downgrades), the volume output is found among others\n";
	return true;
}

// PreflightPredictive's native solver-cache branch: complete, predictive, evidence,
// every frame decodable; the pin is the cache generation, and a rebake breaks it.
bool CheckSolverCachePredictivePreflight(std::string& error)
{
	SolverCache predictive;
	if(!WithSolverCache(predictive,"a complete predictive solver cache passes the native preflight and pins its generation",
		[&](const fs::path& directory,FireSequenceManifest& f,bool loaded,std::string& why){
			if(!loaded || !f.PreflightPredictive(why)) return false;
			FireSequenceManifest playback;
			if(!f.AcquirePlaybackSnapshot(4,playback,why) || playback.CoverageDigest()!=f.CoverageDigest()) return false;
			// Rebake the same key under a new epoch: the pinned generation no longer matches.
			Simulation::CacheSnapshot current;
			if(!Simulation::CacheSnapshot::Open(directory,64u<<20,current,why)) return false;
			SolverCache rebake=predictive; rebake.epoch=std::string(64,'3'); rebake.carbon=0.75f;
			if(!WriteSolverCache(directory,rebake,why,current.Digest())) return false;
			why.clear();
			if(f.AcquirePlaybackSnapshot(4,playback,why) || !Contains(why,"differs from predictive preflight")) return false;
			// Releasing the pin and qualifying again admits the new generation.
			f.ReleasePredictiveGeneration();
			return f.PreflightPredictive(why) && f.AcquirePlaybackSnapshot(4,playback,why);
		},error)) return false;
	SolverCache playing=predictive;
	if(!WithSolverCache(playing,"a rebake the host labels preview is refused by a predictive-qualified binding",
		[&](const fs::path& directory,FireSequenceManifest& f,bool loaded,std::string& why){
			// Preview mode: no generation pin, but the bound manifest says predictive_qualified.
			FireSequenceManifest playback;
			if(!loaded || f.SourceQualification()!="predictive_qualified" ||
				!f.AcquirePlaybackSnapshot(4,playback,why)) return false;
			Simulation::CacheSnapshot current;
			if(!Simulation::CacheSnapshot::Open(directory,64u<<20,current,why)) return false;
			SolverCache rebake=playing; rebake.epoch=std::string(64,'3'); rebake.fidelity="preview";
			if(!WriteSolverCache(directory,rebake,why,current.Digest())) return false;
			why.clear();
			if(f.AcquirePlaybackSnapshot(4,playback,why) || !Contains(why,"qualification changed")) return false;
			// Reopening shows the new qualification.
			FireSequenceManifest reopened;
			return reopened.LoadPlaybackFile((directory/"manifest.cbor").string(),why) &&
				reopened.SourceQualification()=="preview_only" && reopened.AcquirePlaybackSnapshot(4,playback,why);
		},error)) return false;
	SolverCache partial=predictive; partial.seal=false; partial.frames=1;
	if(!WithSolverCache(partial,"an incomplete predictive solver cache is refused",
		[](const fs::path&,FireSequenceManifest& f,bool loaded,std::string& why){
			return loaded && !f.IsComplete() && !f.PreflightPredictive(why) && Contains(why,"incomplete");
		},error)) return false;
	SolverCache corrupt=predictive; corrupt.carbon=-1.0f;
	if(!WithSolverCache(corrupt,"a predictive solver cache whose frame violates the channel constraints is refused",
		[](const fs::path&,FireSequenceManifest& f,bool loaded,std::string& why){
			return loaded && !f.PreflightPredictive(why) && Contains(why,"failed verification");
		},error)) return false;
	std::cout<<"Native predictive preflight: complete + predictive + evidence + all frames, generation pinned\n";
	return true;
}

// schema_version 3: grid.v1 frames carried only by a native cache, an optional steam
// channel (g/m3), and the state domain = fuel, gas and aerosol thermochemistry intersection.
bool CheckSchemaVersion3(std::string& error)
{
	const auto refuses=[](bool predictive,const TemplateEdit& edit,const char* part,std::string& why) {
		Bytes envelope;
		FireSequenceManifest f;
		if(!Template(predictive,edit,envelope,why)) return false;
		const bool ok=edit.keepFrames ? f.LoadCanonicalEnvelope(envelope,"",why) : f.LoadFrameTemplate(envelope,why);
		return !ok && Contains(why,part);
	};
	struct Case { const char* what; bool predictive; TemplateEdit edit; const char* part; };
	TemplateEdit e3; e3.schema=3u;
	TemplateEdit steam=e3; steam.steam=true;
	const Case cases[]={
		{"schema 4 is unsupported",true,[]{TemplateEdit e;e.schema=4u;return e;}(),"schema_version is unsupported"},
		{"schema 3 needs grid.v1 frames",true,[&]{TemplateEdit e=e3;e.encoding="openvdb-v1";return e;}(),"frame_encoding is unsupported"},
		{"schema 1 keeps openvdb-v1 frames",true,[]{TemplateEdit e;e.encoding="grid.v1";return e;}(),"frame_encoding is unsupported"},
		{"schema 2 keeps openvdb-v1 frames",false,[]{TemplateEdit e;e.schema=2u;e.encoding="grid.v1";return e;}(),"frame_encoding is unsupported"},
		{"a schema 3 frame list is refused",true,[&]{TemplateEdit e=e3;e.keepFrames=true;return e;}(),"carried only by a native simulation cache"},
		{"schema 1 has no steam channel",false,[]{TemplateEdit e;e.steam=true;return e;}(),"unknown channel"},
		{"steam is in g/m3",false,[&]{TemplateEdit e=steam;e.steamUnits="kg/m3";return e;}(),"invalid type/units: steam"},
		{"steam is advected material",false,[&]{TemplateEdit e=steam;e.steamSemantics="derived_eulerian_source";return e;}(),"temporal semantics"},
		{"steam background is +0",false,[&]{TemplateEdit e=steam;e.steamBackground=1.0;return e;}(),"background is not +0"},
		// Phase 3: steam without the aerosol water_mist_phase is the V1 wet companion's, which
		// stays preview_only (owner decision 2026-12-14), so it still cannot qualify a record.
		{"steam without water_mist_phase cannot qualify a predictive record",true,steam,
			"without the aerosol water_mist_phase is the preview_only V1 wet companion"},
		{"water_mist_phase needs schema 3",false,[]{TemplateEdit e;e.waterMist=true;return e;}(),"needs schema_version 3"},
		{"water_mist_phase needs a fuel record with H2O(l) (a V1 manifest has none)",false,
			[&]{TemplateEdit e=steam;e.waterMist=true;return e;}(),"names a fuel record without H2O(l)"},
		{"water_mist_phase is H2O(l)",false,[&]{TemplateEdit e=steam;e.v2=true;e.waterMist=true;e.mistSpecies="H2O";return e;}(),
			"is not H2O(l) aerosol_liquid"},
		{"water_mist_phase is aerosol_liquid",false,[&]{TemplateEdit e=steam;e.v2=true;e.waterMist=true;e.mistPhase="liquid";return e;}(),
			"is not H2O(l) aerosol_liquid"},
		// Phase 3 V2 manifest shape: "fuel_record" is the case's V1 record; V2 records come only
		// with "fuel_record_v2" (schema 3), as the counterpart of that V1 record.
		{"a schema 1 sequence embedding a V2 fuel record is refused",false,[]{TemplateEdit e;e.v2InV1Slot=true;return e;}(),
			"this reader admits V1 only"},
		{"a V1 schema 3 sequence embedding a V2 fuel record is refused",false,
			[&]{TemplateEdit e=steam;e.v2InV1Slot=true;return e;}(),"this reader admits V1 only"},
		{"a V2 manifest needs schema 3",false,[]{TemplateEdit e;e.v2=true;e.waterMist=true;return e;}(),
			"needs schema_version 3"},
		{"a V2 manifest carries the water_mist_phase",false,[&]{TemplateEdit e=steam;e.v2=true;return e;}(),
			"needs the aerosol water_mist_phase"},
		{"fuel_record_v2 is the V1 fuel's counterpart",false,
			[&]{TemplateEdit e=steam;e.v2=true;e.waterMist=true;e.v2Fuel="propane";return e;}(),
			"is not the V2 counterpart of its V1 fuel record"},
		{"water_mist_phase is paired with the steam channel",false,
			[&]{TemplateEdit e=e3;e.v2=true;e.waterMist=true;return e;}(),"needs its steam channel"},
		{"schema 3 temperature background is the case ambient",false,
			[&]{TemplateEdit e=steam;e.temperatureBackgroundK=310.0;return e;}(),"not the case ambient temperature"},
		{"a V2 schema 3 temperature background is the case ambient",false,
			[&]{TemplateEdit e=steam;e.v2=true;e.waterMist=true;e.temperatureBackgroundK=310.0;return e;}(),
			"not the case ambient temperature"},
		{"a V2 schema 3 domain is the V2 thermochemistry intersection",false,
			[&]{TemplateEdit e=steam;e.v2=true;e.waterMist=true;e.domainMinimumK=300.0;return e;}(),"is not the intersection"},
		{"schema 3 domain is the thermochemistry intersection (narrower maximum)",true,
			[&]{TemplateEdit e=e3;e.domainMaximumK=2400.0;return e;}(),"is not the intersection"},
		{"schema 3 domain is the thermochemistry intersection (narrower minimum)",true,
			[&]{TemplateEdit e=e3;e.domainMinimumK=310.0;return e;}(),"is not the intersection"},
		// The schema 1 record's [300, 2500] K includes transport and opacity: not the schema 3 rule.
		{"schema 3 domain excludes transport and opacity",true,
			[&]{TemplateEdit e=e3;e.domainMaximumK=2500.0;return e;}(),"is not the intersection"},
	};
	for(const Case& c:cases){
		std::string why;
		if(!refuses(c.predictive,c.edit,c.part,why)){error=std::string("schema 3: ")+c.what+" ("+why+")";return false;}
	}
	// The [250, 5000] K bound cannot be reached with today's records: their intersection is
	// inside it, so a declared domain beyond it already differs from the intersection, and no
	// fixture record with a wider domain exists (the records are pinned, and the case binds them).
	{
		const auto domain=StateDomainK();
		TemplateEdit exact=e3;
		Bytes envelope; FireSequenceManifest f;
		if(!(domain[0]>=250.0 && domain[1]<=5000.0) || !Template(true,exact,envelope,error) ||
			!f.LoadFrameTemplate(envelope,error) || f.TemperatureDomainMinimumK()!=domain[0] ||
			f.TemperatureDomainMaximumK()!=domain[1]){
			error="schema 3 template declaring the fuel/gas/aerosol intersection is refused: "+error;return false;
		}
	}
	{
		// The same narrower domain stays legal at schema 1 (unchanged behaviour).
		TemplateEdit narrow; narrow.domainMaximumK=2400.0;
		Bytes envelope; FireSequenceManifest f;
		if(!Template(true,narrow,envelope,error) || !f.LoadFrameTemplate(envelope,error)){
			error="schema 1 template with a narrower domain is refused: "+error;return false;
		}
	}
	SolverCache multiphase; multiphase.predictive=false; multiphase.fidelity="preview"; multiphase.edit=steam;
	if(!WithSolverCache(multiphase,"a schema 3 preview cache with steam plays",
		[](const fs::path&,FireSequenceManifest& f,bool loaded,std::string& why){
			FireSequencePreparedFrame frame;
			return loaded && f.SchemaVersion()==3u && f.FrameEncoding()=="grid.v1" &&
				f.LoadFrame(4,frame,why) && frame.channels.count("steam") && frame.channels.at("steam").maximum==0.25 &&
				frame.channels.at("carbon").maximum==0.5 && f.PreflightAllFrames(why);
		},error)) return false;
	SolverCache negative=multiphase; negative.steam=-0.25f;
	if(!WithSolverCache(negative,"a negative steam value is refused",
		[](const fs::path&,FireSequenceManifest& f,bool loaded,std::string& why){
			FireSequencePreparedFrame frame;
			return loaded && !f.LoadFrame(4,frame,why) && Contains(why,"physical channel constraints");
		},error)) return false;
	// A V2 run's record (V2 manifest shape, steam paired with water_mist_phase) loads in either
	// qualification on the [250, 5000] K V2 state domain.
	TemplateEdit v2=steam; v2.v2=true; v2.waterMist=true;
	for(bool predictive:{false,true}){
		Bytes envelope; FireSequenceManifest f;
		if(!Template(predictive,v2,envelope,error) || !f.LoadFrameTemplate(envelope,error) || f.SchemaVersion()!=3u ||
			f.TemperatureDomainMinimumK()!=250.0 || f.TemperatureDomainMaximumK()!=5000.0 || !f.EmbeddedRecord("fuel_record_v2")){
			error="a V2 schema 3 template with steam and water_mist_phase is refused: "+error;return false;
		}
	}
	// Owner decision (2026-12-14): predictive qualification of every schema 3 cache fails
	// closed until the owner chooses the evidence cases.  Before Phase 3 a dry predictive
	// schema 3 cache passed the native preflight and was refused later, by Job's domain
	// rule; Phase 3 replaces that rule for V2 records, so the refusal moves to the reader.
	const char* failClosed="schema_version 3 fire cache is fail-closed";
	SolverCache dry; dry.edit=e3;
	if(!WithSolverCache(dry,"a predictive schema 3 cache fails closed",
		[&](const fs::path&,FireSequenceManifest&,bool loaded,std::string& why){
			return !loaded && Contains(why,failClosed);
		},error)) return false;
	SolverCache v2Predictive; v2Predictive.edit=v2;
	if(!WithSolverCache(v2Predictive,"a predictive V2 schema 3 cache (steam, water mist) fails closed",
		[&](const fs::path&,FireSequenceManifest&,bool loaded,std::string& why){
			return !loaded && Contains(why,failClosed);
		},error)) return false;
	SolverCache v2Preview=v2Predictive; v2Preview.fidelity="preview";
	if(!WithSolverCache(v2Preview,"a preview cache plays a qualified V2 record as preview_only",
		[&](const fs::path&,FireSequenceManifest& f,bool loaded,std::string& why){
			FireSequencePreparedFrame frame;
			if(!(loaded && f.SourceQualification()=="preview_only" && f.LoadFrame(4,frame,why) &&
				frame.channels.at("steam").maximum==0.25)) return false;
			return !f.PreflightPredictive(why) && Contains(why,"unqualified");
		},error)) return false;
	// A preview cache: a predictive schema 3 cache now fails closed before its receipts are read.
	SolverCache oldReceipts=dry; oldReceipts.version="5"; oldReceipts.fidelity="preview";
	if(!WithSolverCache(oldReceipts,"a schema 3 cache needs frame.v2 receipts",
		[](const fs::path&,FireSequenceManifest&,bool loaded,std::string& why){
			return !loaded && Contains(why,"needs frame.v2 receipts");
		},error)) return false;
	std::cout<<"Sequence schema_version 3: grid.v1 frames in native caches only, optional steam (g/m3), "
		"state domain = fuel/gas/aerosol intersection; schema 1 and 2 unchanged\n";
	return true;
}

// Collects the library's error log so a refusal can be checked for its reason.
class CaptureLog : public virtual ILogPrinter, public virtual Implementation::Reference
{
public:
	void Print(const LogEvent& event) override
	{
		if (event.eType == eLog_Error || event.eType == eLog_Warning || event.eType == eLog_Fatal)
			text += std::string(event.szMessage) + "\n";
	}
	void Flush() override {}
	std::string text;
protected:
	~CaptureLog() override {}
};

// The scene path: fire_medium (Job::AddFireMedium) on a native solver cache, in preview
// and in predictive mode (which runs the native PreflightPredictive branch).  Refusals are
// checked for their reason, so a different refusal cannot keep a case green.
bool CheckFireMediumOnSolverCache(std::string& error)
{
	// One process-wide printer (the log has no single-printer removal); cleared per call.
	CaptureLog* capture=new CaptureLog();
	GlobalLogPriv()->AddPrinter(capture);
	const auto addMedium=[capture](bool predictiveMode,const fs::path& directory,std::string& log) {
		capture->text.clear();
		IJob* job=nullptr;
		const bool ok=RISE_CreateJob(&job) && job && (!predictiveMode || job->SetFireFidelityMode("predictive")) &&
			job->AddFireMedium("fire",(directory/"manifest.cbor").string().c_str());
		if(job) job->release();
		log=capture->text;
		return ok;
	};
	const auto addMediumV2Steam=[capture](bool predictiveMode,const fs::path& directory,std::string& log) {
		capture->text.clear();
		IJob* job=nullptr;
		FireMediumV2Options opts;
		opts.channelCarbon="carbon";
		opts.channelTemperature="temperature";
		opts.channelReaction="reaction";
		opts.channelVelocity="velocity";
		opts.channelSteam="steam";
		opts.chemModelNone=true;
		opts.thermalCutoffKelvin=500.0;
		const bool ok=RISE_CreateJob(&job) && job && (!predictiveMode || job->SetFireFidelityMode("predictive")) &&
			job->AddFireMediumBoundV2("fire",(directory/"manifest.cbor").string().c_str(),opts);
		if(job) job->release();
		log=capture->text;
		return ok;
	};
	const auto refused=[&](bool predictiveMode,const fs::path& directory,const char* reason,std::string& why) {
		std::string log;
		if(addMedium(predictiveMode,directory,log)){why="fire_medium was bound";return false;}
		if(!Contains(log,reason)){why="refused for another reason: "+log;return false;}
		return true;
	};
	const char* unqualified="fire producer is unqualified";
	const char* unboundSteam="the cache carries channel `steam`, which the medium does not bind";
	const char* domain="declared common temperature domain is not the embedded-record intersection";
	bool ok=true;
	SolverCache predictive;
	ok=ok && WithSolverCache(predictive,"fire_medium binds a predictive solver cache in both modes",
		[&](const fs::path& directory,FireSequenceManifest&,bool loaded,std::string& why){
			std::string log;
			return loaded && addMedium(true,directory,log) && addMedium(false,directory,log) && (why=log).empty();
		},error);
	SolverCache preview=predictive; preview.fidelity="preview";
	ok=ok && WithSolverCache(preview,"fire_medium refuses a preview solver cache in predictive mode as unqualified",
		[&](const fs::path& directory,FireSequenceManifest&,bool loaded,std::string& why){
			std::string log;
			return loaded && addMedium(false,directory,log) && refused(true,directory,unqualified,why);
		},error);
	// Phase 2: schema 3 preview steam caches require explicit channel_steam binding
	// (AddFireMediumBoundV2); omitting channel_steam is refused, while binding it
	// succeeds in preview mode and refuses in predictive mode as unqualified.
	// Dry / predictive schema 3 caches still refuse the wider domain until Phase 3
	// clamped V2 records land.
	TemplateEdit steam; steam.schema=3u; steam.steam=true;
	SolverCache multiphase; multiphase.predictive=false; multiphase.fidelity="preview"; multiphase.edit=steam;
	ok=ok && WithSolverCache(multiphase,"a schema 3 preview steam cache refuses unbound steam, binds via V2 in preview, and refuses predictive",
		[&](const fs::path& directory,FireSequenceManifest& f,bool loaded,std::string& why){
			std::string log;
			if(!(loaded && f.SchemaVersion()==3u)) return false;
			if(!refused(false,directory,unboundSteam,why)) return false;
			if(!addMediumV2Steam(false,directory,log)){why="V2 steam preview bind failed: "+log;return false;}
			if(addMediumV2Steam(true,directory,log)){why="V2 steam predictive unexpectedly bound";return false;}
			if(!Contains(log,unqualified)){why="V2 steam predictive refused for another reason: "+log;return false;}
			// Bound in preview first, then promoted: the relaxed domain must not
			// survive a later switch to predictive (SetFireFidelityMode re-runs the
			// native preflight, which refuses a preview_only cache).
			{
				capture->text.clear();
				IJob* job=nullptr;
				FireMediumV2Options opts;
				opts.channelCarbon="carbon"; opts.channelTemperature="temperature";
				opts.channelReaction="reaction"; opts.channelVelocity="velocity";
				opts.channelSteam="steam"; opts.chemModelNone=true; opts.thermalCutoffKelvin=500.0;
				bool bound=RISE_CreateJob(&job) && job &&
					job->AddFireMediumBoundV2("fire",(directory/"manifest.cbor").string().c_str(),opts);
				const bool promoted=bound && job->SetFireFidelityMode("predictive");
				if(job) job->release();
				if(!bound){why="preview bind before promotion failed: "+capture->text;return false;}
				if(promoted){why="a preview_only steam medium was promoted to predictive after binding";return false;}
				if(!Contains(capture->text,unqualified)){why="promotion refused for another reason: "+capture->text;return false;}
			}
			return true;
		},error);
	// A schema 3 PREVIEW cache without steam (no relaxation applies): the strict domain check
	// itself refuses it, in both modes.  The steam-free cache has nothing unbound, so the
	// earlier channel refusal cannot mask the domain check.
	SolverCache previewNoSteam; previewNoSteam.predictive=false; previewNoSteam.fidelity="preview";
	previewNoSteam.edit.schema=3u;
	ok=ok && WithSolverCache(previewNoSteam,"a schema 3 preview cache without steam is refused by the domain check",
		[&](const fs::path& directory,FireSequenceManifest& f,bool loaded,std::string& why){
			return loaded && f.SchemaVersion()==3u && [&]{for(const auto& ch:f.Channels()) if(ch.name=="steam") return false;return true;}() &&
				refused(false,directory,domain,why);
		},error);
	// Predictive schema 3 caches fail closed (owner decision 2026-12-14), in both modes: the
	// reader refuses them, so fire_medium does too.  (Before Phase 3 this cache passed the
	// preflight and Job's four-record domain rule refused it.)
	const char* failClosed="schema_version 3 fire cache is fail-closed";
	SolverCache dry; dry.edit.schema=3u;
	ok=ok && WithSolverCache(dry,"a predictive schema 3 cache fails closed in fire_medium, in both modes",
		[&](const fs::path& directory,FireSequenceManifest&,bool loaded,std::string& why){
			return !loaded && refused(true,directory,failClosed,why) && refused(false,directory,failClosed,why);
		},error);
	// Phase 3: a V1 schema 3 cache that embeds V2 records (no water_mist_phase) is refused by
	// the reader, so fire_medium refuses it in both modes, for that reason.
	SolverCache v1WithV2; v1WithV2.predictive=false; v1WithV2.fidelity="preview";
	v1WithV2.edit.schema=3u; v1WithV2.edit.v2InV1Slot=true; v1WithV2.refusedTemplate=true;
	ok=ok && WithSolverCache(v1WithV2,"a V1 schema 3 cache embedding V2 records is refused",
		[&](const fs::path& directory,FireSequenceManifest&,bool loaded,std::string& why){
			const char* mixed="this reader admits V1 only";
			return !loaded && Contains(why,mixed) && refused(false,directory,mixed,why) &&
				refused(true,directory,mixed,why);
		},error);
	// A V2 cache (V2 manifest shape, steam paired with water_mist_phase) binds its steam in
	// preview on the schema 3 rule (state domain = V2 fuel/gas/aerosol intersection; V2
	// transport and the opacity record inside their clamped lookup subdomains); predictive
	// mode refuses it (preview_only).
	TemplateEdit v2Steam=steam; v2Steam.v2=true; v2Steam.waterMist=true;
	SolverCache v2Wet; v2Wet.predictive=false; v2Wet.fidelity="preview"; v2Wet.edit=v2Steam;
	ok=ok && WithSolverCache(v2Wet,"a V2 schema 3 preview cache binds its steam in preview, refuses predictive",
		[&](const fs::path& directory,FireSequenceManifest& f,bool loaded,std::string& why){
			std::string log;
			if(!(loaded && f.SchemaVersion()==3u && f.TemperatureDomainMinimumK()==250.0)) return false;
			if(!addMediumV2Steam(false,directory,log)){why="V2 steam preview bind failed: "+log;return false;}
			if(addMediumV2Steam(true,directory,log)){why="V2 steam predictive unexpectedly bound";return false;}
			if(!Contains(log,unqualified)){why="V2 steam predictive refused for another reason: "+log;return false;}
			return true;
		},error);
	capture->release();
	if(!ok) return false;
	std::cout<<"fire_medium binds native solver caches (predictive via the native preflight); refusals name "
		"their reason; V2 caches bind in preview; V1 caches with V2 records and predictive schema 3 caches fail closed\n";
	return true;
}
}

int main(int argc,char** argv)
{
	std::string error;
	try{
		if(argc==1 && CheckMissingRecords(error) && CheckSolverCacheVersions(error) &&
			CheckSolverCacheFidelityCeiling(error) && CheckSolverCachePredictivePreflight(error) &&
			CheckSchemaVersion3(error) && CheckFireMediumOnSolverCache(error)) return 0;
		if(argc>=3 && CheckHistorical(argv[1],argv[2],argc-3,argv+3,error)) return 0;
	} catch(const std::exception& e){error=e.what();}
	std::cerr<<"FAIL: "<<(error.empty()?"expected [source-manifest new-cache-directory [ordinal ...]]":error)<<'\n';
	return 1;
}
