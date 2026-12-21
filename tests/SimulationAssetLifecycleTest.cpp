#include "../src/Library/Managers/GenericManager.h"
#include "../src/Library/Scene.h"
#include <thread>
#include "../src/Library/Job.h"
#include "../src/Library/Interfaces/IJobPriv.h"
#include "../src/Library/Interfaces/IScene.h"
#include "../src/Library/Interfaces/IAnimator.h"
#include "../src/Library/Simulation/SimulationProcess.h"
#include "TestTempDir.h"
#include "../src/Library/Painters/SimulatedGridScalarPainter.h"
#include "../src/Library/Intersection/RayIntersectionGeometric.h"
#include <cstring>
#include <cstddef>
#include <algorithm>
#include "../src/Library/Utilities/FireSequence.h"
#include "../src/Library/Simulation/Fire/FireRunFrames.h"
#include "../src/Library/Materials/HeterogeneousMedium.h"
#include "../src/Library/Materials/HenyeyGreensteinPhaseFunction.h"
#include "../src/Library/Painters/UniformScalarPainter.h"
#include "../src/Library/Geometry/SimulatedPointsGeometry.h"
#include "../src/Library/SceneEditor/LiveSimulation.h"
#include "../src/Library/SceneEditor/SceneEditController.h"
#include "../src/Library/Objects/SnapshotLeafClone.h"
#include "../src/Library/SceneEditor/PainterPreview.h"
#include "../src/Library/Rendering/HyperspectralRadiometricRasterizer.h"
#include "../src/Library/Simulation/SimulationTimeline.h"
#include <filesystem>
#include <fstream>
#include <iostream>
namespace RISE { bool RISE_CreateJobPriv(IJobPriv**); }
namespace {
RISE::Simulation::Bytes GridBytes(float value) {
 using namespace RISE::Simulation;
 GridFrame frame;GridChannel channel;
 channel.name="temperature";channel.units="K";channel.dimensions={{1,1,1}};
 GridBlock block;block.constant=true;block.dimensions={{1,1,1}};block.active={1};
 std::uint32_t bits=0;std::memcpy(&bits,&value,sizeof(bits));block.values={bits};
 channel.blocks.push_back(block);frame.channels.push_back(channel);
 Bytes bytes;std::string error;
 if(!EncodeGrid(frame,std::size_t(16)<<20,bytes,error))return {};
 return bytes;
}
RISE::Simulation::CacheDescription GridDescription(char epoch) {
 RISE::Simulation::CacheDescription d;
 d.key=std::string(64,'a');d.epoch=std::string(64,epoch);d.producer="rise.lifecycle";d.producerVersion="1";
 d.count=3;d.interval=1;d.outputs={{"volume","grid.v1",{{"temperature","K","f32"}}}};
 return d;
}
bool WriteFireCache(const std::filesystem::path& root,char epoch,float carbon,std::string& error,unsigned frames=2) {
 using namespace RISE;using namespace RISE::Implementation;using namespace RISE::Simulation;
 using V=RISECBOR64::Value;
 const auto sealed=FireRun::ManifestBytes(std::string(64,'4'),std::string(64,'5'),"hold",false);
 V original;if(!RISECBOR64::DecodeCanonical(sealed,original,&error))return false;
 V::Members members;
 for(const auto& field:original.Find("payload")->GetMap())
  if(field.first!="frames"&&field.first!="frame_count"&&field.first!="first_frame_index"&&field.first!="last_frame_index")members.push_back(field);
 const auto payload=V::MapValue(members);Bytes bytes,envelope;
 if(!RISECBOR64::Encode(payload,bytes,&error)||!RISECBOR64::Encode(V::MapValue({{"payload",payload},{"sequence_id",V::String(RISECBOR64::SHA256Hex(bytes))}}),envelope,&error))return false;
 FireSequenceManifest record;if(!record.LoadFrameTemplate(envelope,error))return false;
 const auto& map=record.TimeMap();CacheDescription d;
 d.key=std::string(64,'1');d.epoch=std::string(64,epoch);d.producer=FireMethaneSolverId;d.producerVersion=FireMethaneSolverVersion;
 d.firstIndex=map.firstFrameIndex;d.count=2;d.startTime=map.simulationTimeOrigin;d.interval=map.frameStepSeconds;
 d.sceneOrigin=map.sceneTimeOrigin;d.timeScale=map.sceneToSimulationScale;d.hold=true;d.physicalRecords=envelope;
 CacheOutput output{"volume","grid.v1",{}};
 GridFrame grid;
 const auto bits=[](float value){std::uint32_t b;std::memcpy(&b,&value,4);return b;};
 for(const auto& descriptor:record.Channels()) {
  output.channels.push_back({descriptor.name,descriptor.units,descriptor.valueType});
  GridChannel channel;channel.name=descriptor.name;channel.units=descriptor.units;channel.components=std::uint8_t(descriptor.background.size());
  for(unsigned axis=0;axis<3;++axis) {
   channel.dimensions[axis]=std::uint32_t(descriptor.dimensions[axis]);
   channel.indexToWorld[4*axis+axis]=descriptor.voxelSizeMeters[axis];channel.indexToWorld[4*axis+3]=descriptor.originMeters[axis];
   channel.background[axis]=axis<descriptor.background.size()?bits(float(descriptor.background[axis])):0;
  }
  if(channel.name=="carbon"||channel.name=="temperature") {GridBlock block;block.dimensions=channel.dimensions;block.constant=true;block.active={1};block.values={bits(channel.name=="carbon"?carbon:800.0f)};channel.blocks.push_back(block);}
  grid.channels.push_back(channel);
 }
 std::sort(grid.channels.begin(),grid.channels.end(),[](const auto& a,const auto& b){return a.name<b.name;});d.outputs.push_back(output);
 if(!EncodeGrid(grid,std::size_t(64)<<20,bytes,error))return false;
 CacheWriter writer;if(!writer.Begin(root,d,"",false,std::size_t(64)<<20,error))return false;
 for(unsigned index=0;index<frames;++index) {
  Bytes receipt;
  if(!RISECBOR64::Encode(V::MapValue({{"accepted_step",V::Unsigned(index)},{"format",V::String(FireMethaneFrameReceiptFormatV2)},{"grid_sha256",V::String(RISECBOR64::SHA256Hex(bytes))}}),receipt,&error)||
   !writer.Append(map.firstFrameIndex+index,"volume",map.simulationTimeOrigin+index*map.frameStepSeconds,bytes,error,receipt))return false;
 }
 return frames==2?writer.Seal(error):true;
}

}
int main() {
 using namespace RISE;
 unsigned failed=0,passed=0;
 auto check=[&](bool ok,const char* message){ if(ok){++passed;std::cout<<"PASS: lifecycle "<<message<<'\n';}else{++failed;std::cerr<<"FAIL: lifecycle "<<message<<'\n';} };
 const std::filesystem::path dir=TestSupport::ScratchTestRoot("rise-phase1-lifecycle-");
 std::filesystem::create_directories(dir);
 std::string error;
 check(Simulation::AddTrustedCacheRoot(dir,error),"private root accepted");
 const auto scene=dir/"test.RISEscene";
 {std::ofstream out(scene);out<<"RISE ASCII SCENE 7\n"
 "rigid_simulation\n{\n name drop\n frames 2\n cache missing\n body_object ball mass 0.1\n}\n"
 "sphere_geometry\n{\n name sphere\n radius 0.1\n}\n"
 "standard_object\n{\n name ball\n geometry sphere\n position 0 0.5 0\n transform_source drop.bodies[ball]\n}\n";}
 IJobPriv* api=nullptr;
 check(RISE_CreateJobPriv(&api) && api && api->LoadAsciiSceneViaCst(scene.string().c_str()),"fixture loads");
 Job* job=dynamic_cast<Job*>(api);
 if(job) {
  check(job->TransformSourceObjectsOf("drop").size()==1,"source binding exists");
  check(job->AddKeyframe("object","ball","position","0 1 0",1,"linear",nullptr),"derived-key fixture");
  check(job->SetObjectTransformSource("ball","none"),"none clears source");
  check(job->TransformSourceObjectsOf("drop").empty(),"none erases metadata");
  check(!job->GetScene()->GetAnimator()->AreThereAnyKeyframedObjects(),"none erases derived keys");
  check(job->AddKeyframe("object","ball","position","0 2 0",1,"linear",nullptr),"authored-key fixture");
  check(job->SetObjectTransformSource("ball","none") && job->GetScene()->GetAnimator()->AreThereAnyKeyframedObjects(),"unbound none preserves authored animation");
  check(job->SetObjectTransformSource("ball","drop.bodies[ball]"),"rebind succeeds");
  check(job->RemoveObject("ball"),"object removal succeeds");
  check(job->TransformSourceObjectsOf("drop").empty(),"object removal erases source metadata");
  check(!job->GetScene()->GetAnimator()->AreThereAnyKeyframedObjects(),"object removal erases derived keys");
  check(!job->SetObjectTransformSource("missing","none"),"clearing an unknown object refuses");
 }
 // Grid playback uses the committed native codec fixture: scalar channel,
 // nonsymmetric affine lattice, sparse background and three distinct frames.
 Simulation::GridSourceOptions gridOptions;
 gridOptions.output="grid"; gridOptions.channel="density";
 auto* painter=Implementation::SimulatedGridScalarPainter::CreateUnbound(gridOptions);
 RayIntersectionGeometric hit(Ray(Point3(0,0,0),Vector3(0,0,1)),RasterizerState());
 hit.ptIntersection=Point3(-1.75,0.75,4.0); // index (-1,0,2), first active voxel
 check(painter && painter->GetValuesAt(hit).v[0]==0,"unbound grid is zero");
 std::unique_ptr<Simulation::GridCacheSource> grid;
 check(Simulation::GridCacheSource::Open("tests/data/simulation_golden_cache",gridOptions,grid,error),"grid cache opens");
 check(painter->RebindSource(grid,error) && !grid,"grid rebind transfers source");
 const auto firstGeneration=painter->PortGeneration();
 check(firstGeneration>0 && painter->GetValuesAt(hit).v[0]==1,"grid bind samples affine world coordinate");
 hit.ptIntersection=Point3(-1.5,0.75,4.5); // inactive nonbackground index (0,0,3)
 check(painter->GetValuesAt(hit).v[0]==-7,"grid preserves inactive nonbackground samples");
 hit.ptIntersection=Point3(-1.75,0.75,4.0);
 check(painter->PrepareAssetForRender({0.5,0.5,0.5},error,nullptr) && painter->GetValuesAt(hit).v[0]==2,"grid scrub installs next frame");
 const auto secondGeneration=painter->PortGeneration();
 check(secondGeneration>firstGeneration,"grid changes advance generation");
 check(painter->PrepareAssetForRender({0.5,0.5,0.5},error,nullptr) && painter->PortGeneration()==secondGeneration,"same grid frame does not advance generation");
 std::function<void()> rollback;
 check(painter->PrepareAssetForRender({1,1,1},error,&rollback) && painter->GetValuesAt(hit).v[0]==3,"grid transactional prepare");
 if(rollback)rollback();
 check(painter->GetValuesAt(hit).v[0]==2 && painter->PortGeneration()>secondGeneration,"grid rollback restores values with monotonic generation");
 check(painter->AcquireAssetFreeze(error),"grid freeze acquires");
 check(!painter->PrepareAssetForRender({0,0,0},error,nullptr) && error=="mutation_frozen","grid frozen scrub refuses");
 check(!painter->UnbindSource(grid,error) && painter->HasSource(),"grid frozen unbind refuses");
 check(painter->ReleaseAssetFreeze(error),"grid freeze releases intact");
 check(painter->UnbindSource(grid,error) && grid && !painter->HasSource() && painter->GetValuesAt(hit).v[0]==0,"grid unbind keeps painter identity and clears values");
 gridOptions.channel="velocity";
 std::unique_ptr<Simulation::GridCacheSource> vectorGrid;
 check(!Simulation::GridCacheSource::Open("tests/data/simulation_golden_cache",gridOptions,vectorGrid,error),"vector grid refuses scalar binding");


 const auto partialRoot=dir/"partial-grid";
 Simulation::GridSourceOptions partialOptions;partialOptions.output="volume";
 {
  Simulation::CacheWriter writer;
  check(writer.Begin(partialRoot,GridDescription('1'),"",false,std::size_t(16)<<20,error) && writer.Append(0,"volume",0,GridBytes(300),error),"partial grid first frame publishes");
  auto* hold=Implementation::SimulatedGridScalarPainter::Create(partialRoot.string(),partialOptions,error);
  partialOptions.missing=Simulation::MeshMissingPolicy::Hide;
  auto* hide=Implementation::SimulatedGridScalarPainter::Create(partialRoot.string(),partialOptions,error);
  hit.ptIntersection=Point3(0,0,0);
  check(hold && hide,"partial grid painters bind");
  if(hold&&hide) {
   check(hold->PrepareAssetForRender({1,1,1},error,nullptr) && hold->GetValuesAt(hit).v[0]==300,"partial missing hold preserves installed frame");
   check(hide->PrepareAssetForRender({1,1,1},error,nullptr) && hide->GetValuesAt(hit).v[0]==0,"partial missing hide samples zero");
   check(writer.Append(1,"volume",1,GridBytes(400),error),"partial next frame publishes");
   check(hold->PrepareAssetForRender({1,1,1},error,nullptr) && hide->PrepareAssetForRender({1,1,1},error,nullptr) &&
    hold->GetValuesAt(hit).v[0]==400 && hide->GetValuesAt(hit).v[0]==400,"partial painters see newly published frame");
  }
  if(hold)hold->release();if(hide)hide->release();
  partialOptions.predictive=true;
  std::unique_ptr<Simulation::GridCacheSource> refused;
  check(!Simulation::GridCacheSource::Open(partialRoot,partialOptions,refused,error),"predictive binding refuses incomplete grid cache");
 }
 if(job) {
  SimulatedGridScalarPainterOptions refreshOptions;refreshOptions.output="volume";
  check(job->AddSimulatedGridScalarPainter("live-temperature",partialRoot.string().c_str(),refreshOptions),"job adds partial grid for refresh");
  auto* live=dynamic_cast<Implementation::SimulatedGridScalarPainter*>(job->GetScalarPainters()->GetItem("live-temperature"));
  const void* identity=live;
  std::filesystem::remove_all(partialRoot);
  bool changed=false;
  check(job->RefreshGridSources(changed,error) && changed && live && !live->HasSource() && live->GetValuesAt(hit).v[0]==0,"deleted cache unbinds existing grid painter");
  {
   Simulation::CacheWriter writer;
   check(writer.Begin(partialRoot,GridDescription('2'),"",false,std::size_t(16)<<20,error) && writer.Append(0,"volume",0,GridBytes(700),error),"replacement grid epoch publishes");
  }
  check(job->RefreshGridSources(changed,error) && changed && live->HasSource() && live->GetValuesAt(hit).v[0]==700 && identity==live,"replacement grid rebinds same painter identity");
  check(job->RemoveScalarPainter("live-temperature"),"refreshed grid painter removes");
 }
 hit.ptIntersection=Point3(-1.75,0.75,4.0);
 if(job) {
		// Prepared render workers share the scene's invalidation counter.
		const unsigned generation = job->GetLightTopologyGeneration();
		std::vector<std::thread> workers;
		for( unsigned i = 0; i < 4; ++i ) {
			workers.emplace_back([job] {
				for( unsigned n = 0; n < 100000; ++n ) job->BumpLightTopologyGeneration();
			});
		}
		for( auto& worker : workers ) worker.join();
		check(job->GetLightTopologyGeneration() == generation + 400000,
			"concurrent light topology changes lose no generations");

		struct PreparingJob : Job {
			using Job::BeginPreparedRequest;
			using Job::EndPreparedRequest;
		};
		auto* preparing = new PreparingJob;
		std::string diagnostic;
		g_cstFinalizeDiagSink = &diagnostic;
		SimulatedGridScalarPainterOptions bad;
		bad.endPolicy = "invalid";
		check(!preparing->AddSimulatedGridScalarPainter("bad", "empty", bad) &&
			diagnostic.find("invalid") != std::string::npos, "bad grid policy explains rejected option");
		diagnostic.clear();
		const bool started = preparing->BeginPreparedRequest();
		check(started && !preparing->AddSimulatedGridScalarPainterFromSimulation("bad", "missing", bad) &&
			diagnostic.find("mutation_frozen") != std::string::npos, "frozen grid mutation reports a diagnostic");
		diagnostic = "first error";
		check(!preparing->AddSimulatedGridScalarPainter("bad", "empty", bad) &&
			diagnostic == "first error", "grid failure preserves first diagnostic");
		g_cstFinalizeDiagSink = nullptr;
		if( started ) preparing->EndPreparedRequest();
		preparing->release();

  SimulatedGridScalarPainterOptions authored;
  authored.output="grid";authored.channel="density";
  const auto cache=std::filesystem::absolute("tests/data/simulation_golden_cache").string();
  check(job->AddSimulatedGridScalarPainter("density",cache.c_str(),authored),"job adds grid painter");
  static_assert(offsetof(SimulatedGridScalarPainterOptions,version)==0,"version must lead the options");
  auto unknown=authored;
  unknown.version=2;
  check(authored.version==1 && !job->AddSimulatedGridScalarPainter("unknown",cache.c_str(),unknown)
        && !job->GetScalarPainters()->GetItem("unknown"),"unknown grid options version refused before registration");
  SimulatedGridScalarPainterOptions inferred;inferred.output=nullptr;inferred.channel="density";
  check(job->AddSimulatedGridScalarPainter("inferred-grid",cache.c_str(),inferred),"grid cache binding infers its sole grid output");
  job->RemoveScalarPainter("inferred-grid");
  auto* installed=dynamic_cast<Implementation::SimulatedGridScalarPainter*>(job->GetScalarPainters()->GetItem("density"));
  std::vector<Simulation::TimelineRange> ranges;
  check(job->DescribeTimeVaryingAssets(ranges,true) && ranges.size()==1 && ranges[0].kind==Simulation::TimelineRange::SimulatedGrid && ranges[0].framesAvailable==3,"grid-only timeline has all frames");
  const auto lights=job->GetLightTopologyGeneration();unsigned meshes=0;
  check(Implementation::InstallSimulatedMeshesAtTime(*job,1,meshes,error) && installed && installed->GetValuesAt(hit).v[0]==3,"grid-only viewport installs without bound geometry");
  check(job->GetLightTopologyGeneration()>lights,"viewport asset install advances light topology");
 }
 painter->release();


 Implementation::SimulatedPointsGeometry::Options pointOptions;pointOptions.source.output="points";
 auto* points=Implementation::SimulatedPointsGeometry::CreateUnbound(pointOptions);
 std::unique_ptr<Simulation::PointsCacheSource> pointSource;
 check(Simulation::PointsCacheSource::Open("tests/data/simulation_golden_cache",pointOptions.source,pointSource,error),"points source opens");
 check(points->RebindSource(pointSource,error) && !pointSource && points->HasSource() && !points->Hidden() && points->PointCount()>0,"points rebind installs initial frame");
 check(points->AcquireAssetFreeze(error) && !points->UnbindSource(pointSource,error) && error=="mutation_frozen","points frozen unbind refuses");
 check(points->ReleaseAssetFreeze(error) && points->UnbindSource(pointSource,error) && pointSource && !points->HasSource() && points->Hidden(),"points unbind hides same geometry");
 check(points->RebindSource(pointSource,error) && !points->Hidden(),"points source rebind recovers hidden geometry");
 points->release();
 const auto parsedGrid=dir/"grid.RISEscene";
 {std::ofstream out(parsedGrid);out<<"RISE ASCII SCENE 7\nsimulated_grid_scalar_painter\n{\n name grid-temperature\n cache "
  <<partialRoot.string()<<"\n output volume\n channel temperature\n}\n";}
 IJobPriv* parsed=nullptr;
 check(RISE_CreateJobPriv(&parsed) && parsed && parsed->LoadAsciiSceneViaCst(parsedGrid.string().c_str()),"grid scalar scene chunk derives");
 check(parsed && parsed->GetScalarPainters()->GetItem("grid-temperature") && !parsed->GetPainters()->GetItem("grid-temperature"),"grid scalar chunk registers in scalar manager only");
 if(parsed)parsed->release();
 for(unsigned family=0;family<4;++family) {
  const auto renderScene=dir/("prepared-mlt-"+std::to_string(family)+".RISEscene");
  {std::ofstream out(renderScene);out<<"RISE ASCII SCENE 7\n"
   "film\n{\n width 2\n height 2\n}\n"
   "orthographic_camera\n{\n location 0 0 1\n lookat 0 0 0\n up 0 1 0\n viewport_scale 1 1\n}\n"
   "uniformcolor_painter\n{\n name white\n color 1 1 1\n}\n"
   "lambertian_luminaire_material\n{\n name glow\n exitance white\n scale 1\n material none\n}\n"
   "clippedplane_geometry\n{\n name plane\n pta -1 -1 0\n ptb 1 -1 0\n ptc 1 1 0\n ptd -1 1 0\n doublesided FALSE\n}\n"
   "standard_object\n{\n name emitter\n geometry plane\n material glow\n}\n"
   "standard_shader\n{\n name global\n shaderop DefaultPathTracing\n}\n"
   "simulated_grid_scalar_painter\n{\n name density\n cache "<<std::filesystem::absolute("tests/data/simulation_golden_cache").string()<<"\n output grid\n channel density\n}\n"
   <<(family?"mlt_spectral_rasterizer":"mlt_rasterizer")<<"\n{\n bootstrap_samples "<<8<<"\n chains 1\n mutations_per_pixel 1\n max_eye_depth 2\n max_light_depth 2\n pixel_filter box\n oidn_denoise FALSE\n";
   if(family)out<<" hwss "<<(family==2?"TRUE":"FALSE")<<"\n";
   out<<"}\n";}
  IJobPriv* renderApi=nullptr;
  const bool loaded=RISE_CreateJobPriv(&renderApi)&&renderApi&&renderApi->LoadAsciiSceneViaCst(renderScene.string().c_str());
  check(loaded,"prepared MLT scene loads");
  auto* renderJob=dynamic_cast<Job*>(renderApi);
  if(loaded&&renderJob) {
   auto* density=dynamic_cast<Implementation::SimulatedGridScalarPainter*>(renderJob->GetScalarPainters()->GetItem("density"));
   hit.ptIntersection=Point3(-1.75,0.75,4.0);
   if(family==3) {
    check(renderJob->SetMLTRasterizer(2,2,0,1,1,0.3,"global",true,false,StabilityConfig()),"API installs refusing zero-bootstrap rasterizer");
    check(!renderJob->RasterizeAtSceneTime(0.5) && !dynamic_cast<IFireRasterizerState*>(renderJob->GetRasterizer())->LastRenderCompleted() && density->GetValuesAt(hit).v[0]==1,"failed prepared render restores initial asset frame");
    renderApi->release();continue;
   }
   check(renderJob->RasterizeAtSceneTime(0.5) && dynamic_cast<IFireRasterizerState*>(renderJob->GetRasterizer())->LastRenderCompleted() && density->GetValuesAt(hit).v[0]==2,"prepared MLT still completes at selected asset time");
   check(renderJob->RasterizeAnimation(0,1,2,false,false) && dynamic_cast<IFireRasterizerState*>(renderJob->GetRasterizer())->LastRenderCompleted() && density->GetValuesAt(hit).v[0]==3,"prepared MLT animation completes at final asset time");
   struct Refuse:IRenderPreparationController {
    bool PrepareMediaForRender(const RenderTimeSupport&,std::string& e)override{e="test refusal";return false;}
    bool AcquireRenderFreeze(std::string&)override{return true;}
    bool ReleaseRenderFreeze(std::string&)override{return true;}
   } refuse;
   renderJob->GetRasterizer()->RasterizeScenePrepared(*renderJob->GetScene(),0,refuse,nullptr,nullptr);
   check(!dynamic_cast<IFireRasterizerState*>(renderJob->GetRasterizer())->LastRenderCompleted(),"prepared MLT refusal clears prior completion");
  }
  if(renderApi)renderApi->release();
 }
 {
  Simulation::GridSourceOptions fireOptions;fireOptions.output="volume";
  auto* temperature=Implementation::SimulatedGridScalarPainter::CreateUnbound(fireOptions);
  auto* carbon=new Implementation::UniformScalarPainter(1e-6);
  auto* phase=new HenyeyGreensteinPhaseFunction(0);
  struct RebuildableFire:MultichannelHeterogeneousMedium {
   using MultichannelHeterogeneousMedium::MultichannelHeterogeneousMedium;
   using MultichannelHeterogeneousMedium::RebuildFireDerivedStructuresForRender;
			mutable unsigned lookups = 0;
			MediumCoefficients GetCoefficients(const Point3& pt) const override
			{
				++lookups;
				return MultichannelHeterogeneousMedium::GetCoefficients(pt);
			}
  };
  auto* fire=new RebuildableFire(*carbon,*temperature,2,2,2,Point3(0,0,0),Point3(1e-6,1e-6,1e-6),
   1,0.3,1800,0.2,0.2,5,1,0.2,0.2,*phase);
  carbon->release();phase->release();
  check(fire->IsValid() && !fire->IsBound() && !fire->IsFireMedium() && fire->LookupCarbon(Point3(0,0,0))==0,"unbound grid-driven fire defers temperature bake and is transparent");
		const Ray probe(Point3(-1e-6, 5e-7, 5e-7), Vector3(1, 0, 0));
		const auto checkVacuum = [&] {
			fire->lookups = 0;
			check(fire->ClipDistanceToBounds(probe, 1) == 1, "unbound fire does not clip shadow segments");
			check(fire->EvalTransmittance(probe, 1)[0] == 1 && fire->EvalTransmittanceNM(probe, 1, 550) == 1 &&
				fire->EvalDistancePdf(probe, 1, false, 1) == 1 && fire->EvalDistancePdfNM(probe, 1, false, 1, 550) == 1 &&
				fire->lookups == 0, "vacuum transmittance and survival skip the lattice");
		};
		checkVacuum();
  std::unique_ptr<Simulation::GridCacheSource> source;
  check(Simulation::GridCacheSource::Open(partialRoot,fireOptions,source,error) && temperature->RebindSource(source,error),"fire temperature grid binds");
  const bool staleFire=!fire->FireDerivedStructuresCurrent();const bool rebuiltFire=fire->RebuildFireDerivedStructuresForRender();
  check(staleFire && rebuiltFire && fire->IsBound() && fire->IsFireMedium() && fire->LookupTemperature(Point3(5e-7,5e-7,5e-7))>699,"grid-driven fire rebakes on source generation");

		check(fire->EvalTransmittance(probe, 1)[0] < 1 && fire->lookups > 0,
			"bound fire resumes lattice transport");
  std::unique_ptr<Simulation::GridCacheSource> rebound;
  check(Simulation::GridCacheSource::Open(partialRoot,fireOptions,rebound,error) && temperature->RebindSource(rebound,error),"fire transactional rebake source changes");
  const auto previousEmission=fire->ForTest_FireEmissionGeneration();std::function<void()> restoreFire;
  check(fire->RebuildFireDerivedStructuresForRender(&restoreFire) && bool(restoreFire),"fire rebake provides rollback");
  if(restoreFire)restoreFire();
  check(fire->ForTest_FireEmissionGeneration()==previousEmission && fire->IsBound(),"fire rollback restores prior derived generation and binding");
  const auto majorant=fire->ForTest_FireMajorantGeneration();
  std::unique_ptr<Simulation::GridCacheSource> old;
  check(temperature->UnbindSource(old,error) && fire->RebuildFireDerivedStructuresForRender() && !fire->IsFireMedium() && fire->LookupCarbon(Point3(0,0,0))==0 && fire->ForTest_FireMajorantGeneration()>majorant,"grid-driven fire unbind clears old volume and advances derived generation");
		checkVacuum();
  temperature->release(); // the medium owns the retained scalar input
  check(fire->RebuildFireDerivedStructuresForRender(),"grid-driven fire retains scalar painter lifetime");
  fire->release();
 }
 {
  const auto fireRoot=dir/"fire-sequence";const auto scenePath=dir/"fire-sequence.RISEscene";
  {std::ofstream out(scenePath);out<<"RISE ASCII SCENE 7\n"
   "simulation_cache\n{\n name source-fire\n cache "<<fireRoot.string()<<"\n}\n"
   "fire_medium\n{\n name smoke\n fidelity_mode preview\n source source-fire.volume\n channel_carbon carbon\n channel_temperature temperature\n channel_reaction reaction\n channel_velocity velocity\n chem_model none\n}\n";}
  IJobPriv* sequenceApi=nullptr;
  check(RISE_CreateJobPriv(&sequenceApi)&&sequenceApi&&sequenceApi->LoadAsciiSceneViaCst(scenePath.string().c_str()),"missing native fire scene loads");
  auto* sequenceJob=dynamic_cast<Job*>(sequenceApi);
  auto* medium=sequenceJob?dynamic_cast<const MultichannelHeterogeneousMedium*>(sequenceJob->GetMedium("smoke")):nullptr;
  check(medium && !medium->IsBound() && !medium->IsFireMedium(),"missing fire source retains an unbound fire medium identity");
  Point3 fireBoundsMin,fireBoundsMax;
  check(medium && medium->IsHomogeneous() && !medium->GetBoundingBox(fireBoundsMin,fireBoundsMax),"unbound fire exposes uniform vacuum without synthetic bounds");
  if(sequenceJob&&medium) {
   SceneEditController controller(*sequenceApi,nullptr);
   bool refreshed=false;
   check(controller.RefreshSimulationFrames(refreshed,error) && !refreshed,"unchanged source polling does not park the viewport");
   check(WriteFireCache(fireRoot,'2',0.5f,error),"native fire fixture publishes");
   bool changed=false;
   check(controller.RefreshSimulationFrames(refreshed,error) && refreshed && medium->IsBound() && medium->IsFireMedium() && sequenceJob->GetMedium("smoke")==medium,"external native fire arrival poll rebinds in place");
   check(!medium->IsHomogeneous() && medium->GetBoundingBox(fireBoundsMin,fireBoundsMax),"bound fire exposes its heterogeneous cache domain");
   check(controller.RefreshSimulationFrames(refreshed,error) && !refreshed,"unchanged bound source polling does not rebind");

   check(sequenceJob->SetGlobalMedium("smoke") && sequenceApi->HasTimeVaryingAssets(),"rebound global fire participates in prepared rendering");
   const double cameraPosition[3]={0,0,-2},cameraTarget[3]={0,0,0},cameraUp[3]={0,1,0},cameraOrientation[3]={0,0,0},cameraShift[2]={0,0};
   HyperspectralRadiometricConfig sequenceConfig;sequenceConfig.wavelengthsNm={500,600};sequenceConfig.samplesPerPixel=1;sequenceConfig.outputPrefix=(dir/"sequence-sweep").string();
   check(sequenceJob->SetFilm(1,1,1)&&sequenceJob->AddPinholeCamera("sequence-camera",cameraPosition,cameraTarget,cameraUp,0.6,0,0,0,cameraOrientation,cameraShift)&&sequenceJob->SetHyperspectralRadiometricRasterizer(sequenceConfig),"native fire hyperspectral fixture configures");
   const bool sequenceRendered=sequenceJob->Rasterize();
   const auto* sequenceRaster=dynamic_cast<const Implementation::HyperspectralRadiometricRasterizer*>(sequenceJob->GetRasterizer());
   const auto sequenceMetadata=sequenceRaster?sequenceRaster->PreparedFireMetadata():FrameStoreOutput::Metadata();
   check(sequenceRendered&&!sequenceMetadata.activeFireMedia.empty()&&sequenceMetadata.activeFireMedia[0].mediaKind=="sequence_backed"&&!sequenceMetadata.activeFireMedia[0].preparedInputId.empty(),"hyperspectral native sequence publishes selected prepared input provenance");
   std::vector<unsigned char> first;check(medium->BuildBakedChannelRecord(first),"bound fire channel record available");
   const IMedium* frozen=Implementation::CloneMediumForSnapshot(medium);
   std::filesystem::remove_all(fireRoot);
   check(controller.RefreshSimulationFrames(refreshed,error) && refreshed && !medium->IsBound() && !medium->IsFireMedium(),"external native fire deletion poll unbinds in place");
   check(medium->IsHomogeneous() && !medium->GetBoundingBox(fireBoundsMin,fireBoundsMax),"deleted fire returns to uniform vacuum without stale bounds");

   std::vector<unsigned char> frozenRecord;
   const auto* frozenFire=dynamic_cast<const MultichannelHeterogeneousMedium*>(frozen);
   check(frozenFire && frozenFire!=medium && frozenFire->IsBound() && frozenFire->BuildBakedChannelRecord(frozenRecord) && frozenRecord==first,"fire snapshot retains pre-deletion channel state");
   if(frozen)frozen->release();
   check(sequenceJob->SetFireFidelityMode("predictive") && !sequenceJob->RefreshDynamicFireMedia(error) && error.find("unbound")!=std::string::npos,"deleted predictive fire source refuses empty rendering");
   sequenceJob->SetFireFidelityMode("preview");
   check(WriteFireCache(fireRoot,'3',0.25f,error),"replacement native fire epoch publishes");
   std::vector<unsigned char> second;
   check(sequenceJob->RefreshFireSources(changed,error) && changed && medium->IsBound() && medium->BuildBakedChannelRecord(second) && first!=second && sequenceJob->GetMedium("smoke")==medium,"replacement native fire epoch installs changed channels on same medium");
   std::filesystem::remove_all(fireRoot);
   check(WriteFireCache(fireRoot,'4',0.75f,error),"changed bound native fire epoch publishes");
   std::vector<unsigned char> third;
   check(sequenceJob->RefreshFireSources(changed,error) && changed && medium->IsBound() && medium->BuildBakedChannelRecord(third) && third!=second,"bound fire epoch replacement updates channels in place");
   std::filesystem::remove_all(fireRoot);
   check(WriteFireCache(fireRoot,'5',0.5f,error,0),"replacement native fire epoch without frames publishes");
   check(sequenceJob->RefreshFireSources(changed,error) && changed && !medium->IsBound(),"replacement epoch without frames hides stale fire channels");
  }
  if(sequenceApi)sequenceApi->release();
 }
 {
  const auto spectralGrid=dir/"spectral-grid";
  {Simulation::CacheWriter writer;
   check(writer.Begin(spectralGrid,GridDescription('7'),"",false,std::size_t(16)<<20,error)&&
    writer.Append(0,"volume",0,GridBytes(800),error)&&writer.Append(1,"volume",1,GridBytes(900),error),"spectral grid publishes two temperatures");}
  const auto staticScene=dir/"static-hyperspectral.RISEscene";
  {std::ofstream out(staticScene);out<<"RISE ASCII SCENE 7\n"
   "scene_options\n{\nscene_unit 1\nfidelity_mode preview\n}\n"
   "film\n{\nwidth 1\nheight 1\n}\n"
   "pinhole_camera\n{\nname camera\nlocation 0 0 -2\nlookat 0 0 0\nup 0 1 0\nfov 45\n}\n"
   "scalar_painter\n{\nname carbon\nvalue 0.000001\n}\n"
   "simulated_grid_scalar_painter\n{\nname temperature\ncache "<<spectralGrid.string()<<"\nchannel temperature\n}\n"
   "multichannel_heterogeneous_medium\n{\nname fire\nchannel_carbon painter carbon\nchannel_temperature painter temperature\nchem_model none\nbake_resolution 2 2 2\nbbox_min 0 0 0\nbbox_max 0.000001 0.000001 0.000001\noptical_record fire_optics_v1\n}\n"
   "global_medium\n{\nmedium fire\n}\n";}
  IJobPriv* spectralApi=nullptr;RISE_CreateJobPriv(&spectralApi);
  auto* spectral=dynamic_cast<Job*>(spectralApi);
  HyperspectralRadiometricConfig config;config.wavelengthsNm={500,600};config.samplesPerPixel=1;config.outputPrefix=(dir/"static-sweep").string();
  const bool setup=spectral&&spectral->LoadAsciiSceneViaCst(staticScene.string().c_str())&&spectral->SetHyperspectralRadiometricRasterizer(config);
  check(setup,"static fire hyperspectral fixture loads");
  if(setup) {
   auto* raster=dynamic_cast<Implementation::HyperspectralRadiometricRasterizer*>(spectral->GetRasterizer());
   check(raster&&!raster->GetFrameStore(),"dedicated sweep has no synthetic RGB frame store");
   if(raster) {
    raster->RasterizeScene(*spectral->GetScene(),nullptr,nullptr);
    check(!raster->LastRenderCompleted()&&raster->LastError().find("preflight")!=std::string::npos,"raw hyperspectral fire entry refuses missing provenance authorization");
   }
   const bool rendered=spectral->Rasterize();
   if(!rendered&&raster)std::cerr<<"hyperspectral error: "<<raster->LastError()<<std::endl;
   check(rendered&&raster&&raster->LastSnapshots().size()==2,"Job hyperspectral fire render publishes prepared bands");
   if(rendered&&raster) {
    bool good=true;
    for(const auto& frame:raster->LastSnapshots()) {
     RISECBOR64::Value value;
     good=good&&RISECBOR64::DecodeCanonical(frame.identity.provenance,value,&error);
     const auto* fire=value.Find("fire_provenance");
     good=good&&fire&&fire->Find("active_fire_media")&&fire->Find("render_fidelity_status")&&fire->Find("render_fidelity_status")->GetText()=="preview";
    }
    check(good,"each spectral band carries canonical static fire fidelity and source metadata");
    std::ifstream in(raster->LastManifestPath());const std::string manifest((std::istreambuf_iterator<char>(in)),{});
    check(manifest.find("fire_provenance_cbor_hex")!=std::string::npos&&manifest.find("fire_provenance_sha256")!=std::string::npos,"sweep manifest carries fire provenance identity");
    const auto before=raster->PreparedFireMetadata();
    check(FrameStoreOutput::ValidateFireOutputMetadata(before,error),"new hyperspectral kind passes unchanged fire metadata schema checks");
    const auto blocker=std::filesystem::path(config.outputPrefix+"_500nm.exr");
    std::filesystem::remove(blocker);std::filesystem::create_directory(blocker);
    check(!spectral->RasterizeAtSceneTime(1),"hyperspectral publication failure is reported");
    const auto afterFailure=raster->PreparedFireMetadata();
    const auto* sampled=dynamic_cast<const Implementation::SimulatedGridScalarPainter*>(spectral->GetScalarPainters()->GetItem("temperature"));
    RayIntersectionGeometric probe(Ray(Point3(0,0,0),Vector3(0,0,1)),nullRasterizerState);probe.ptIntersection=Point3(0,0,0);
    check(!before.activeFireMedia.empty()&&!afterFailure.activeFireMedia.empty()&&before.activeFireMedia[0].authoredConfigDigest==afterFailure.activeFireMedia[0].authoredConfigDigest&&sampled&&sampled->GetValuesAt(probe).v[0]==800,"failed spectral render restores both asset frame and prior fire metadata");
    std::filesystem::remove(blocker);
    const bool advanced=spectral->RasterizeAtSceneTime(1);
    const auto after=raster->PreparedFireMetadata();
    check(advanced&&!after.activeFireMedia.empty()&&after.activeFireMedia[0].authoredConfigDigest!=before.activeFireMedia[0].authoredConfigDigest&&sampled->GetValuesAt(probe).v[0]==900,"spectral render installs target grid and refreshes authored fire digest before preflight");

   }
   struct Preparation: IRenderPreparationController {
    unsigned prepared=0,acquired=0,released=0;double time=0;
    bool PrepareMediaForRender(const RenderTimeSupport& support,std::string&)override{++prepared;time=support.nominal;return true;}
    bool AcquireRenderFreeze(std::string&)override{++acquired;return true;}
    bool ReleaseRenderFreeze(std::string&)override{++released;return true;}
   } preparation;
   const double zero[3]={0,0,0};
   spectral->AddHomogeneousMedium("vacuum",zero,zero,"isotropic",0);spectral->SetGlobalMedium("vacuum");
   if(raster)raster->RasterizeScenePrepared(*spectral->GetScene(),2.5,preparation,nullptr,nullptr);
   if(raster&&!raster->LastRenderCompleted())std::cerr<<"prepared hyperspectral error: "<<raster->LastError()<<std::endl;
   check(raster&&raster->LastRenderCompleted()&&preparation.prepared==1&&preparation.acquired==1&&preparation.released==1&&preparation.time==2.5,"prepared hyperspectral still prepares target time and releases freeze");
  }
  {
   // A color selector with identical inputs is also an identity wrapper.
   // Grid temperature must propagate through the supported color-to-scalar bridge.
   std::ifstream input(staticScene);
   std::string compositeText((std::istreambuf_iterator<char>(input)),{});
   const std::string direct="channel_temperature painter temperature\n";
   const auto at=compositeText.find(direct);
   if(at!=std::string::npos)compositeText.replace(at,direct.size(),"channel_temperature painter selected-temperature\n");
   compositeText.insert(compositeText.find("multichannel_heterogeneous_medium\n"),
    "expression_painter\n{\nname temperature-color\nexpr sample_scalar(temperature)\n}\n"
    "checker_painter\n{\nname temperature-selector\ncolora temperature-color\ncolorb temperature-color\n}\n"
    "scalar_painter\n{\nname selected-temperature\npainter temperature-selector\nchannel R\n}\n");
   const auto compositeScene=dir/"color-composite-grid-fire.RISEscene";
   {std::ofstream out(compositeScene);out<<compositeText;}
   IJobPriv* compositeApi=nullptr;
   const bool loaded=RISE_CreateJobPriv(&compositeApi)&&compositeApi&&compositeApi->LoadAsciiSceneViaCst(compositeScene.string().c_str());
   check(loaded,"color-composite fire grid fixture loads");
   auto* compositeJob=dynamic_cast<Job*>(compositeApi);
   if(loaded&&compositeJob) {
    const auto* fire=dynamic_cast<const MultichannelHeterogeneousMedium*>(compositeJob->GetMedium("fire"));
    const Point3 point(5e-7,5e-7,5e-7);
    const double before=fire?fire->LookupTemperature(point):0;
    unsigned installed=0;
    const bool advanced=Implementation::InstallSimulatedMeshesAtTime(*compositeJob,1,installed,error);
    RayIntersectionGeometric probe(Ray(Point3(0,0,0),Vector3(0,0,1)),nullRasterizerState);probe.ptIntersection=point;
    const auto* selected=compositeJob->GetScalarPainters()->GetItem("selected-temperature");
    check(advanced&&selected&&selected->GetValuesAt(probe).v[0]>899,"color-composite scalar source advances to 900 K");
    if(fire)std::cout<<"color-composite fire temperature before="<<before<<" after="<<fire->LookupTemperature(point)<<'\n';
    check(advanced&&fire&&before>799&&fire->LookupTemperature(point)>before+90,
     "fire rebakes grid dependencies through a color selector");
   }
   if(compositeApi)compositeApi->release();
  }
  {
   // A scalar expression is a supported identity wrapper around the grid;
   // static fire must not keep the bake from the wrapper's initial frame.
   std::ifstream input(staticScene);
   std::string wrappedText((std::istreambuf_iterator<char>(input)),{});
   const std::string direct="channel_temperature painter temperature\n";
   const auto at=wrappedText.find(direct);
   if(at!=std::string::npos)wrappedText.replace(at,direct.size(),"channel_temperature painter wrapped-temperature\n");
   wrappedText.insert(wrappedText.find("multichannel_heterogeneous_medium\n"),"scalar_painter\n{\nname wrapped-temperature\nexpression sample_scalar(temperature)\n}\n");
   const auto wrappedScene=dir/"wrapped-grid-fire.RISEscene";
   {std::ofstream out(wrappedScene);out<<wrappedText;}
   IJobPriv* wrappedApi=nullptr;
   const bool loaded=RISE_CreateJobPriv(&wrappedApi)&&wrappedApi&&wrappedApi->LoadAsciiSceneViaCst(wrappedScene.string().c_str());
   check(loaded,"expression-wrapped fire grid fixture loads");
   auto* wrappedJob=dynamic_cast<Job*>(wrappedApi);
   if(loaded&&wrappedJob) {
    const auto* fire=dynamic_cast<const MultichannelHeterogeneousMedium*>(wrappedJob->GetMedium("fire"));
    const Point3 point(5e-7,5e-7,5e-7);
    const double before=fire?fire->LookupTemperature(point):0;
    RayIntersectionGeometric warmProbe(Ray(Point3(0,0,0),Vector3(0,0,1)),nullRasterizerState);warmProbe.ptIntersection=point;
    const auto* wrapped=wrappedJob->GetScalarPainters()->GetItem("wrapped-temperature");
    check(wrapped&&wrapped->GetValuesAt(warmProbe).v[0]>799,"wrapped source evaluation warms expression memo at first frame");
    unsigned installed=0;
    const bool advanced=Implementation::InstallSimulatedMeshesAtTime(*wrappedJob,1,installed,error);
    RayIntersectionGeometric probe(Ray(Point3(0,0,0),Vector3(0,0,1)),nullRasterizerState);
    probe.ptIntersection=point;
    const auto* grid=wrappedJob->GetScalarPainters()->GetItem("temperature");
    check(advanced&&grid&&grid->GetValuesAt(probe).v[0]>899,"wrapped fire source grid advances to 900 K");
    check(advanced&&fire&&before>799&&fire->LookupTemperature(point)>before+90,
     "fire rebakes when a sample_scalar expression's grid advances");
    check(wrapped&&wrapped->GetValuesAt(warmProbe).v[0]>899,"wrapped source evaluation invalidates the old frame memo");
    std::filesystem::remove_all(spectralGrid);bool changed=false;
    check(wrappedJob->RefreshGridSources(changed,error)&&changed&&Implementation::InstallSimulatedMeshesAtTime(*wrappedJob,1,installed,error)&&fire&&!fire->IsBound()&&fire->LookupCarbon(point)==0,"wrapped grid deletion makes its retained fire medium unbound");
    std::string pendingText=wrappedText;
    const auto cacheAt=pendingText.find("cache "+spectralGrid.string()+"\n");
    if(cacheAt!=std::string::npos)pendingText.replace(cacheAt,std::string("cache "+spectralGrid.string()+"\n").size(),"source pending-temperature\n");
    pendingText.insert(pendingText.find("simulated_grid_scalar_painter\n"),"simulation_cache\n{\nname pending-temperature\ncache "+spectralGrid.string()+"\n}\n");
    const auto pendingScene=dir/"pending-wrapped-fire.RISEscene";{std::ofstream out(pendingScene);out<<pendingText;}
    IJobPriv* pendingApi=nullptr;RISE_CreateJobPriv(&pendingApi);auto* pending=dynamic_cast<Job*>(pendingApi);
    const bool pendingLoaded=pending&&pending->LoadAsciiSceneViaCst(pendingScene.string().c_str());
    const auto* pendingFire=pendingLoaded?dynamic_cast<const MultichannelHeterogeneousMedium*>(pending->GetMedium("fire")):nullptr;
    check(pendingLoaded&&pendingFire&&!pendingFire->IsBound(),"initially missing grid behind expression defers fire bake without invalid zero-K temperature");
    {Simulation::CacheWriter writer;check(writer.Begin(spectralGrid,GridDescription('8'),"",false,std::size_t(16)<<20,error)&&writer.Append(0,"volume",0,GridBytes(850),error),"wrapped replacement temperature publishes");}
    check(pendingLoaded&&pending->RefreshGridSources(changed,error)&&changed&&Implementation::InstallSimulatedMeshesAtTime(*pending,0,installed,error)&&pendingFire->IsBound()&&pendingFire->LookupTemperature(point)>849,"wrapped fire initial cache arrival binds and bakes the new temperature");
    if(pendingApi)pendingApi->release();

   }
   if(wrappedApi)wrappedApi->release();
  }
  if(spectralApi)spectralApi->release();
 }
 {
  // An omitted output stays unresolved until a previously missing foreign
  // cache arrives; its sole grid output need not be called "volume".
  const auto lateRoot=dir/"late-inferred-grid";
  const auto lateScene=dir/"late-inferred-grid.RISEscene";
  {std::ofstream out(lateScene);out<<"RISE ASCII SCENE 7\n"
   "simulation_cache\n{\n name late-cache\n cache "<<lateRoot.string()<<"\n}\n"
   "simulated_grid_scalar_painter\n{\n name late-density\n source late-cache\n channel density\n}\n";}
  IJobPriv* lateApi=nullptr;
  const bool loaded=RISE_CreateJobPriv(&lateApi)&&lateApi&&lateApi->LoadAsciiSceneViaCst(lateScene.string().c_str());
  check(loaded,"late inferred grid fixture loads without a cache");
  auto* lateJob=dynamic_cast<Job*>(lateApi);
  if(loaded&&lateJob) {
   auto* latePainter=dynamic_cast<Implementation::SimulatedGridScalarPainter*>(lateJob->GetScalarPainters()->GetItem("late-density"));
   check(latePainter&&!latePainter->HasSource(),"late inferred grid starts unbound");
   SimulatedGridScalarPainterOptions explicitPort;explicitPort.output="volume";explicitPort.channel="density";
   check(lateJob->AddSimulatedGridScalarPainterFromSimulation("late-explicit","late-cache",explicitPort),"explicit late grid port starts unbound");

   std::filesystem::copy("tests/data/simulation_golden_cache",lateRoot,std::filesystem::copy_options::recursive);
   bool changed=false;
   const bool refreshed=lateJob->RefreshGridSources(changed,error);
   RayIntersectionGeometric probe(Ray(Point3(0,0,0),Vector3(0,0,1)),nullRasterizerState);
   probe.ptIntersection=Point3(-1.75,0.75,4.0);
   check(refreshed&&changed&&latePainter&&latePainter->HasSource()&&latePainter->GetValuesAt(probe).v[0]==1,
    "late cache arrival infers its sole grid output and installs samples");
   const auto* explicitPainter=dynamic_cast<const Implementation::SimulatedGridScalarPainter*>(lateJob->GetScalarPainters()->GetItem("late-explicit"));
   check(explicitPainter&&!explicitPainter->HasSource(),"automatic arrival selection does not override an explicit output");
   std::filesystem::remove_all(lateRoot);
   {Simulation::CacheWriter writer;auto description=GridDescription('9');
    description.outputs={{"renamed-grid","grid.v1",{{"density","unitless","f32"}}}};
    Simulation::GridFrame frame;Simulation::Bytes bytes;
    check(Simulation::DecodeGrid(GridBytes(42),std::size_t(16)<<20,frame,error),"late replacement grid fixture decodes");
    frame.channels[0].name="density";frame.channels[0].units="unitless";
    check(Simulation::EncodeGrid(frame,std::size_t(16)<<20,bytes,error)&&writer.Begin(lateRoot,description,"",false,std::size_t(16)<<20,error)&&writer.Append(0,"renamed-grid",0,bytes,error),"late replacement publishes another sole output name");}
   probe.ptIntersection=Point3(0,0,0);
   check(lateJob->RefreshGridSources(changed,error)&&changed&&latePainter->HasSource()&&latePainter->GetValuesAt(probe).v[0]==42,"automatic output selection follows replacement epoch without changing painter identity");

  }
  if(lateApi)lateApi->release();
 }
 {
  // A 2D floor/planar grid (dimensions={nx,ny,1}, nx>1||ny>1) such as a fire
  // char bed must sample bilinearly in (x,y) on its single z slice regardless
  // of surface height z, while still returning background outside (x,y).
  const auto bedRoot=dir/"planar-bed-cache";
  Simulation::CacheWriter writer;
  auto d=GridDescription('b');
  d.count=1;d.outputs={{"bed","grid.v1",{{"temperature","K","f32"}}}};
  Simulation::GridFrame frame;Simulation::GridChannel ch;
  ch.name="temperature";ch.units="K";ch.origin={{0,0,0}};ch.dimensions={{2,2,1}};
  ch.indexToWorld={{0.1,0,0,0, 0,0.1,0,0, 0,0,0.1,0, 0,0,0,1}};
  const auto pack=[](float v){std::uint32_t u=0;std::memcpy(&u,&v,sizeof(u));return u;};
  ch.background[0]=pack(300.0f);
  Simulation::GridBlock b;b.origin={{0,0,0}};b.dimensions={{2,2,1}};b.constant=false;b.active={0x0f};
  b.values={pack(500.0f),pack(600.0f),pack(700.0f),pack(800.0f)};
  ch.blocks.push_back(b);frame.channels.push_back(ch);
  Simulation::Bytes bytes;
  check(Simulation::EncodeGrid(frame,std::size_t(16)<<20,bytes,error)&&
   writer.Begin(bedRoot,d,"",false,std::size_t(16)<<20,error)&&
   writer.Append(0,"bed",0,bytes,error)&&writer.Seal(error),"2D planar bed cache writes and seals");
  Simulation::GridSourceOptions bedOpts;bedOpts.output="bed";bedOpts.channel="temperature";
  auto* bedPainter=Implementation::SimulatedGridScalarPainter::Create(bedRoot.string(),bedOpts,error);
  check(bedPainter!=nullptr,"2D planar bed painter opens");
  if(bedPainter) {
   RayIntersectionGeometric hit(Ray(Point3(0,0,0),Vector3(0,0,1)),nullRasterizerState);
   hit.ptIntersection=Point3(0.05,0.05,0.0);
   const double atFloor=bedPainter->GetValuesAt(hit).v[0];
   hit.ptIntersection=Point3(0.05,0.05,0.08);
   const double aboveFloor=bedPainter->GetValuesAt(hit).v[0];
   hit.ptIntersection=Point3(0.50,0.50,0.08);
   const double outsideXY=bedPainter->GetValuesAt(hit).v[0];
   check(std::fabs(atFloor-650.0)<1e-3&&std::fabs(aboveFloor-650.0)<1e-3&&std::fabs(outsideXY-300.0)<1e-3,
    "2D planar bed grid projects z onto its floor slice while preserving XY background");
   bedPainter->release();
  }
 }
 if(api)api->release();
 std::cout<<passed<<" passed, "<<failed<<" failed\n";return failed?1:0;
}
