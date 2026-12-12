#include "../src/Library/Simulation/SimulationHost.h"
#include "../src/Library/Cst/Cst.h"
#include "../src/Library/SceneEditor/ConnectionLegality.h"
#include "../src/Library/Parsers/AsciiCommandParser.h"
#include "../src/Library/Job.h"
#include "../src/Library/Simulation/SimulationTransform.h"
#include "../src/Library/Interfaces/IAnimator.h"
#include "../src/Library/Interfaces/IScene.h"
#include "../src/Library/Simulation/Rigid/RigidSolver.h"
#include "../src/Library/Interfaces/IGeometryManager.h"
#include "../src/Library/Interfaces/IObjectManager.h"
#include "TestTempDir.h"
#include <algorithm>
#include <fstream>
#include <iostream>
using namespace RISE;
using namespace RISE::Cst;
namespace {
unsigned passed=0,failed=0;
void Check(bool good,const char* message) {if(good){++passed;std::cout<<"PASS: "<<message<<'\n';}else{++failed;std::cerr<<"FAIL: "<<message<<'\n';}}
bool Contains(const std::vector<NodeId>& ids,NodeId id) {return std::find(ids.begin(),ids.end(),id)!=ids.end();}
const std::string producers="RISE ASCII SCENE 7\nfire_simulation\n{\nname gas\n}\nfire_simulation\n{\nname other\n}\ncloth_simulation\n{\nname cloth\n}\n";
void CheckRename(const std::string& consumer,const std::string& path,const std::string& from,const std::string& to) {
 const Document doc=ParseToCst(producers+consumer);
 const NodeId gas=DocFindByName(doc,"fire_simulation/gas"),use=DocFindByName(doc,path);
 Check(gas!=0 && use!=0,"simulation-DSL fixture identities exist");
 Check(Contains(DocEditClosure(doc,gas),use),"simulation-DSL dependency participates in closure");
 std::vector<std::string> diagnostics;const Document renamed=DocRename(doc,gas,"steam",&diagnostics);
 const std::string text=SerializeCst(renamed);
 Check(diagnostics.empty() && text.find(to)!=std::string::npos && text.find(from)==std::string::npos,"simulation-DSL atomic rename preserves syntax and output suffix");
}
}
int main() {
 Check(ConnectionLegality::OutputPipe("simulated_grid_scalar_painter",ChunkCategory::Painter)==ParameterPipe::Scalar,"grid-painter scalar pipe");
 Check(!ConnectionLegality::IsColorCapable("simulated_grid_scalar_painter",ChunkCategory::Painter),"grid-painter excludes color pipe");
 Check(!ConnectionLegality::IsFunction2DCapable("simulated_grid_scalar_painter",ChunkCategory::Painter),"grid-painter excludes Function2D dual registration");
 Check(ConnectionLegality::CheckConnectionByKeyword("rough_dielectric_material","ior","simulated_grid_scalar_painter",ChunkCategory::Painter).legal,"grid-painter legal physical scalar connection");
 CheckRename("simulated_points_geometry\n{\nname points\nsource gas.particles\n}\n","simulated_points_geometry/points","source gas.particles","source steam.particles");
 CheckRename("cloth_simulation\n{\nname fed\nport_source surface_air from gas.volume via gas_sample turbulence=none aux gas.volume time_offset 0.25\n}\n","cloth_simulation/fed","from gas.volume","from steam.volume");
 CheckRename("simulation_group\n{\nname group\nconnect gas.volume -> cloth.surface_air via gas_sample turbulence=none aux gas.volume\n}\n","simulation_group/group","connect gas.volume","connect steam.volume");
 CheckRename("simulation_group\n{\nname group\nowned gas cloth\n}\n","simulation_group/group","owned gas cloth","owned steam cloth");
 CheckRename("simulation_group\n{\nname group\nmember_order cloth gas\n}\n","simulation_group/group","member_order cloth gas","member_order cloth steam");
 CheckRename("standard_object\n{\nname posed\ntransform_source gas.bodies[ball]\n}\n","standard_object/posed","transform_source gas.bodies[ball]","transform_source steam.bodies[ball]");
 {
  const auto d=ParseToCst(producers+"simulation_group\n{\nname bad\nconnect gas.volume ->\n}\n");std::vector<std::string> errors;
  const auto renamed=DocRename(d,DocFindByName(d,"fire_simulation/gas"),"steam",&errors);
  Check(SerializeCst(renamed)==SerializeCst(d) && !errors.empty(),"malformed simulation DSL refuses whole rename");
 }
 {
  MaintainedReferenceGraph mg(ParseToCst(producers+"simulation_group\n{\nname group\nmember_order gas cloth\n}\n"));
  const NodeId group=DocFindByName(mg.Doc(),"simulation_group/group"),gas=DocFindByName(mg.Doc(),"fire_simulation/gas"),other=DocFindByName(mg.Doc(),"fire_simulation/other");
  mg.SetParamValue(group,"member_order",0,"other cloth");
  Check(!Contains(mg.EditClosure(gas),group) && Contains(mg.EditClosure(other),group),"maintained simulation DSL edit updates dependency graph");
 }
 {
  const auto d=ParseToCst(producers+"simulation_group\n{\nname group\nconnect other.volume -> cloth.surface_air via gas_sample label=gas aux gas.volume time_offset 0.5\n}\n");
  std::vector<std::string> errors;
  const auto r=DocRename(d,DocFindByName(d,"fire_simulation/gas"),"steam",&errors);
  Check(errors.empty() && SerializeCst(r).find("via gas_sample label=gas aux steam.volume time_offset 0.5")!=std::string::npos,"aux-only reference rename preserves adapter arguments");
 }
 {
  const std::string objects="RISE ASCII SCENE 7\nstandard_object\n{\nname shape\n}\nstandard_object\n{\nname replacement\n}\n";
  const std::vector<std::pair<std::string,std::string>> fields={
   {"cloth_simulation","follow_object shape\npin u0 follow shape"},
   {"cloth_simulation","collider_port shape collider_surface"},
   {"rigid_simulation","body_object shape mass 1"},
   {"rigid_simulation","body ball sphere 1 surface shape"},
   {"liquid_simulation","body_object shape mass 1"}
  };
  for(const auto& field:fields) {
   const auto d=ParseToCst(objects+field.first+"\n{\nname sim\n"+field.second+"\n}\n");
   const auto target=DocFindByName(d,"standard_object/shape"),sim=DocFindByName(d,field.first+"/sim");
   Check(Contains(DocEditClosure(d,target),sim),"schema sceneInputs participate in reference closure");
   std::vector<std::string> errors;const auto renamed=DocRename(d,target,"renamed",&errors);
   Check(errors.empty() && SerializeCst(renamed).find("shape")==std::string::npos,"schema sceneInputs rename atomically with object references");
  }
  MaintainedReferenceGraph graph(ParseToCst(objects+"cloth_simulation\n{\nname sim\ncollider_port shape collider_surface\n}\n"));
  const auto sim=DocFindByName(graph.Doc(),"cloth_simulation/sim"),shape=DocFindByName(graph.Doc(),"standard_object/shape"),replacement=DocFindByName(graph.Doc(),"standard_object/replacement");
  graph.SetParamValue(sim,"collider_port",0,"replacement collider_surface");
  Check(!Contains(graph.EditClosure(shape),sim) && Contains(graph.EditClosure(replacement),sim),"maintained schema Text edit refreshes sceneInputs");
 }

 {
  Job* job=new Job();
  const auto d=ParseToCst("RISE ASCII SCENE 7\nrigid_simulation\n{\nname drop\nbody_object ball mass 0.1\n}\nsphere_geometry\n{\nname sphere\nradius 0.1\n}\nstandard_object\n{\nname ball\ngeometry sphere\ntransform_source drop.bodies[ball]\n}\n");
  std::vector<std::string> errors;
  Check(DeriveToJob(d,*job,&errors)>0 && job->TransformSourceObjectsOf("drop").size()==1,"object transform-source fixture derives");
  const auto ball=DocFindByName(d,"standard_object/ball");
  const auto cleared=DocRemoveParam(d,ball,"transform_source");
  Check(DeriveToJobIncremental(cleared,*job,{ball},&errors)>0 && job->TransformSourceObjectsOf("drop").empty(),"removing transform_source clears incremental object binding");
  job->release();
 }

 {
  Job* job=new Job();
  const auto d=ParseToCst("RISE ASCII SCENE 7\nscalar_painter\n{\nname density\nvalue 1\n}\n");std::vector<std::string> errors;
  Check(DeriveToJob(d,*job,&errors)>0,"scalar removal fixture derives");
  const std::string tokens[]={"scalarpainter","density"};
  Check(Implementation::AsciiCommandParser::ParseRemove(tokens,2,*job,nullptr),"remove scalarpainter dispatches scalar manager");
  Check(!Implementation::AsciiCommandParser::ParseRemove(tokens,2,*job,nullptr),"remove scalarpainter missing name refuses");
  job->release();
 }
 {
  // body_object uses its scene object name as the emitted transform body name.
  // Renaming that object must update dependent body selectors or refuse atomically.
  const auto d=ParseToCst("RISE ASCII SCENE 7\nrigid_simulation\n{\nname drop\nbody_object ball mass 0.1\n}\nsphere_geometry\n{\nname sphere\nradius 0.1\n}\nstandard_object\n{\nname ball\ngeometry sphere\ntransform_source drop.bodies[ball]\n}\n");
  std::vector<std::string> errors;
  const auto renamed=DocRename(d,DocFindByName(d,"standard_object/ball"),"orb",&errors);
  const std::string text=SerializeCst(renamed);
  const bool refused=text==SerializeCst(d) && !errors.empty();
  const bool coherent=errors.empty() && text.find("body_object orb mass 0.1")!=std::string::npos && text.find("transform_source drop.bodies[orb]")!=std::string::npos;
  Check(refused || coherent,"scene-object rename preserves body_object transform selectors or refuses atomically");
 }
 {
  // A failed incremental Finalize must restore both the original geometry
  // and its simulation binding, so a subsequent live/bake refresh can find it.
  Job* job=new Job();
  const auto d=ParseToCst("RISE ASCII SCENE 7\ncloth_simulation\n{\nname fabric\n}\nsimulated_mesh_geometry\n{\nname sheet\nsource fabric.surface\n}\n");
  std::vector<std::string> errors;std::string sim,output;
  Check(DeriveToJob(d,*job,&errors)>0 && job->SimulationOfGeometry("sheet",sim,output) && sim=="fabric" && output=="surface","rollback fixture has simulation binding");
  const IGeometry* original=job->GetGeometries()->GetItem("sheet");
  const auto sheet=DocFindByName(d,"simulated_mesh_geometry/sheet");
  const auto bad=DocSetParamValue(d,sheet,"source",0,"fabric.missing_output");
  Check(DeriveToJobIncremental(bad,*job,{sheet},&errors)==0,"missing simulation output edit is refused");
  Check(job->GetGeometries()->GetItem("sheet")==original,"failed simulation edit restores original geometry");
  Check(job->SimulationOfGeometry("sheet",sim,output) && sim=="fabric" && output=="surface","failed simulation edit restores simulation binding");
  errors.clear();
  Check(DeriveToJobIncremental(d,*job,{sheet},&errors)>0 && job->SimulationOfGeometry("sheet",sim,output),"successful simulation edit retains replacement binding");
  Check(job->RemoveGeometry("sheet") && !job->SimulationOfGeometry("sheet",sim,output),"successful geometry removal erases binding");
  Check(job->AddSphereGeometry("sheet",0.2) && !job->SimulationOfGeometry("sheet",sim,output),"same-name ordinary geometry has no stale simulation binding");
  job->release();
 }
 {
  // An incremental batch may clear one source before another object's
  // Finalize fails. A rejected batch must retain the pre-edit binding.
  Job* job=new Job();
  const auto d=ParseToCst("RISE ASCII SCENE 7\nrigid_simulation\n{\nname drop\nbody ball sphere 0.1\n}\nsphere_geometry\n{\nname sphere\nradius 0.1\n}\nstandard_object\n{\nname first\ngeometry sphere\ntransform_source drop.bodies[ball]\n}\nstandard_object\n{\nname second\ngeometry sphere\ntransform_source none\n}\n");
  std::vector<std::string> errors;
  Check(DeriveToJob(d,*job,&errors)>0 && job->TransformSourceObjectsOf("drop").size()==1,"batch rollback fixture has one transform binding");
  const auto first=DocFindByName(d,"standard_object/first"),second=DocFindByName(d,"standard_object/second");
  const auto cleared=DocRemoveParam(d,first,"transform_source");
  const auto bad=DocSetParamValue(cleared,second,"transform_source",0,"missing.bodies[ball]");
  Check(DeriveToJobIncremental(bad,*job,{first,second},&errors)==0,"batch with unknown transform simulation refuses");
  const auto bindings=job->TransformSourceObjectsOf("drop");
  Check(bindings.size()==1 && bindings.front()=="first","failed incremental batch restores cleared transform-source binding");
  job->release();
 }
 {
  // body_object contributes the object name to the solver's separate body
  // namespace. A scene-object rename cannot collide with an analytic body.
  const auto d=ParseToCst("RISE ASCII SCENE 7\nrigid_simulation\n{\nname drop\nframes 2\nbody orb sphere 0.1 contact off\nbody_object ball mass 0.1 contact off\n}\nsphere_geometry\n{\nname sphere\nradius 0.1\n}\nstandard_object\n{\nname ball\ngeometry sphere\n}\n");
  Job* original=new Job();std::vector<std::string> errors;
  std::vector<Simulation::SceneSimulationPlan> plans;
  std::vector<Simulation::SceneSimulationSpec> specs;std::string error;
  Check(Simulation::RegisterRigidSolver(error) && DeriveToJob(d,*original,&errors)>0 && original->PlanSimulations(plans,specs,error) && plans.size()==1 && plans.front().configured,"body-name collision fixture plans before rename");
  if(!plans.empty()) std::cout<<"original planning: "<<plans.front().error<<'\n';
  errors.clear();
  const auto renamed=DocRename(d,DocFindByName(d,"standard_object/ball"),"orb",&errors);
  const bool refused=SerializeCst(renamed)==SerializeCst(d) && !errors.empty();
  Job* changed=new Job();std::vector<std::string> deriveErrors;
  plans.clear();specs.clear();error.clear();
  const bool coherent=errors.empty() && DeriveToJob(renamed,*changed,&deriveErrors)>0 && changed->PlanSimulations(plans,specs,error) && plans.size()==1 && plans.front().configured;
  if(!plans.empty()) std::cout<<"renamed planning: "<<plans.front().error<<'\n';
  Check(refused || coherent,"scene-object rename refuses a body_object collision in the solver body namespace");
  changed->release();original->release();
 }
 {
		// Rebinding a pose must preserve the live object and unrelated scene state.
  const std::string path=TestSupport::ScratchTestRoot("rise-cst-transform-fallback-")+".RISEscene";
  {std::ofstream out(path);out<<"RISE ASCII SCENE 7\nrigid_simulation\n{\nname drop\nbody ball sphere 0.1\nbody orb sphere 0.1\n}\nsphere_geometry\n{\nname sphere\nradius 0.1\n}\nstandard_object\n{\nname first\ngeometry sphere\ntransform_source drop.bodies[ball]\n}\n";}
  Job* job=new Job();
  Check(job->LoadAsciiSceneViaCst(path.c_str()),"transform fallback fixture loads retained document");
		const auto* original = job->GetObjects()->GetItem("first");
		Check(job->ApplyCstParamEdit("first","object","position",0,"3 0 0")==1 &&
			job->GetObjects()->GetItem("first") == original, "bound-object edit is incremental");
  const auto* object=job->GetObjects()->GetItem("first");
  Check(object && object->GetFinalTransformMatrix()._30==3 && job->TransformSourceObjectsOf("drop")==std::vector<std::string>{"first"},"incremental edit preserves transform binding and applies authored pose");
  Check(job->ApplyCstParamEdit("first","object","transform_source",0,"drop.bodies[orb]")==1 && job->GetObjects()->GetItem("first")==original &&
   job->GetCstDocument() && SerializeCst(*job->GetCstDocument()).find("transform_source drop.bodies[orb]")!=std::string::npos &&
   job->TransformSourceObjectsOf("drop")==std::vector<std::string>{"first"},"valid transform-source update succeeds incrementally");
  job->release();
 }
	{
		using namespace Simulation;
		const std::filesystem::path root = TestSupport::ScratchRunDir("rise_cst_pose_", "cache");
		std::string error;
		CacheDescription description;
		description.producer = "test.transforms";
		description.producerVersion = "1";
		description.count = 2;
		description.interval = 1;
		description.outputs = {{"bodies", TransformCodec, {{"position", "m", "f64x3"}}}};
		const std::size_t budget = 1u << 20;
		CacheWriter writer;
		bool ready = MakeCacheKey("test.transforms", "1", RISECBOR64::Value::MapValue({}), {}, description.key, error);
		description.epoch = DeriveEpoch(description.key, "");
		ready = ready && writer.Begin(root, description, "", false, budget, error);
		for (unsigned index = 0; index < 2; ++index) {
			TransformFrame frame;
			frame.time = index;
			frame.bodies.resize(2);
			frame.bodies[0].name = "ball";
			frame.bodies[0].position[0] = index;
			frame.bodies[1].name = "orb";
			frame.bodies[1].position[0] = 2 * index;
			Bytes bytes;
			ready = ready && EncodeTransforms(frame, budget, bytes, error) &&
				writer.Append(index, "bodies", index, bytes, error);
		}
		Check(ready && writer.Seal(error), "two-body transform fixture publishes");
		const std::string path = TestSupport::ScratchTestRoot("rise-cst-motion-") + ".RISEscene";
		{
			std::ofstream out(path);
			out << "RISE ASCII SCENE 7\nsimulation_cache\n{\nname drop\ncache " << root.string() << "\n}\n"
				"sphere_geometry\n{\nname sphere\nradius 0.1\n}\n"
				"standard_object\n{\nname first\ngeometry sphere\nposition 1 0 0\ntransform_source drop.bodies[ball]\n}\n"
				"rigid_simulation\n{\nname late\nbody ball sphere 0.1\n}\n"
				"timeline\n{\nelement first\nparam position\ntime 2\nvalue 9 0 0\n}\n";
		}
		auto* job = new Job();
		Check(job->LoadAsciiSceneViaCst(path.c_str()), "cached transform fixture loads");
		const auto* original = job->GetObjects()->GetItem("first");
		auto follows = [&](double position) {
			job->GetScene()->GetAnimator()->EvaluateAtTime(1);
			const auto* object = job->GetObjects()->GetItem("first");
			return original && object == original && object->GetFinalTransformMatrix()._30 == position;
		};
		Check(follows(2), "initial trajectory applies the cached displacement");
		const int moved = job->ApplyCstParamEdit("first", "object", "position", 0, "4 0 0");
		Check(moved == 1 && follows(5), "moving an animated object replaces derived keys in place");
		const int rebound = job->ApplyCstParamEdit("first", "object", "transform_source", 0, "drop.bodies[orb]");
		Check(rebound == 1 && follows(6), "switching to another body replaces its motion");
		const int invalid = job->ApplyCstParamEdit("first", "object", "transform_source", 0, "drop.bodies[missing]");
		Check(invalid == 0 && follows(6), "missing cached body leaves the last accepted motion intact");
		job->GetScene()->GetAnimator()->EvaluateAtTime(2);
		Check(job->GetObjects()->GetItem("first")->GetFinalTransformMatrix()._30 == 9,
			"explicit key after generated poses survives a cached rebind");
		auto current = std::make_shared<CacheSnapshot>();
		Check(CacheSnapshot::Open(root, budget, *current, error), "live transform snapshot opens");
		unsigned reads = 0;
		job->SetLiveTransformProvider("drop", [&] { ++reads; return current; });
		const int live = job->ApplyCstParamEdit("first", "object", "position", 0, "5 0 0");
		Check(live == 1 && reads == 1 && follows(7), "an edit samples one generation of a live source");
		const auto text = SerializeCst(*job->GetCstDocument());
		const int forward = job->ApplyCstParamEdit("first", "object", "transform_source", 0, "late.bodies[ball]");
		Check(forward == 0 && follows(7) && text == SerializeCst(*job->GetCstDocument()),
			"an edit cannot create a forward reference that would fail on reload");
		job->release();
	}
	{
		// A source can coexist with explicit default tracks, including ones
		// with non-linear interpolation. Rebind and clear must match reload.
		const auto path = TestSupport::ScratchTestRoot("rise-cst-authored-") + ".RISEscene";
		{
			std::ofstream out(path);
			out << "RISE ASCII SCENE 7\nrigid_simulation\n{\nname drop\nbody ball sphere 0.1\nbody orb sphere 0.1\n}\n"
				"sphere_geometry\n{\nname sphere\nradius 0.1\n}\n"
				"standard_object\n{\nname first\ngeometry sphere\ntransform_source drop.bodies[ball]\n}\n"
				"timeline\n{\nelement first\nparam position\ninterpolator cosine\ntime 0\nvalue 0 0 0\ntime 1\nvalue 7 0 0\n}\n"
				"timeline\n{\nelement first\nparam orientation\ntime 0\nvalue 0 0 0\ntime 1\nvalue 0 0 54\n}\n";
		}
		auto* job = new Job();
		Check(job->LoadAsciiSceneViaCst(path.c_str()), "source with authored timeline loads");
		const auto* original = job->GetObjects()->GetItem("first");
		auto matchesReload = [&](const char* parameter, const char* value) {
			const int edited = job->ApplyCstParamEdit("first", "object", parameter, 0, value);
			std::ofstream(path) << SerializeCst(*job->GetCstDocument());
			auto* reloaded = new Job();
			bool ok = edited == 1 && original == job->GetObjects()->GetItem("first") &&
				reloaded->LoadAsciiSceneViaCst(path.c_str());
			for (const double time : {0., 0.25, 1.}) {
				if (!ok) break;
				job->GetScene()->GetAnimator()->EvaluateAtTime(time);
				reloaded->GetScene()->GetAnimator()->EvaluateAtTime(time);
				const auto& a = original->GetFinalTransformMatrix();
				const auto& b = reloaded->GetObjects()->GetItem("first")->GetFinalTransformMatrix();
				ok = a._30 == b._30 && a._00 == b._00 && a._01 == b._01 && (time != 1 || a._30 == 7);
			}
			reloaded->release();
			return ok;
		};
		Check(matchesReload("position", "3 0 0"), "position edit keeps authored motion on a source");
		Check(matchesReload("transform_source", "drop.bodies[orb]"), "rebind keeps authored motion");
		Check(matchesReload("transform_source", "none"), "clear keeps authored motion");
		job->release();
	}
 std::cout<<passed<<" passed, "<<failed<<" failed\n";return failed?1:0;
}
