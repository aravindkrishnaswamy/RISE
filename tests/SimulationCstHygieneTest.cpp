#include "../src/Library/Cst/Cst.h"
#include "../src/Library/SceneEditor/ConnectionLegality.h"
#include "../src/Library/Parsers/AsciiCommandParser.h"
#include "../src/Library/Job.h"
#include <algorithm>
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
 std::cout<<passed<<" passed, "<<failed<<" failed\n";return failed?1:0;
}
