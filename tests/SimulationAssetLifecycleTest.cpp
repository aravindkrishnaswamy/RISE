#include "../src/Library/Job.h"
#include "../src/Library/Interfaces/IJobPriv.h"
#include "../src/Library/Interfaces/IScene.h"
#include "../src/Library/Interfaces/IAnimator.h"
#include "../src/Library/Simulation/SimulationProcess.h"
#include "TestTempDir.h"
#include <filesystem>
#include <fstream>
#include <iostream>
namespace RISE { bool RISE_CreateJobPriv(IJobPriv**); }
int main() {
 using namespace RISE;
 unsigned failed=0,passed=0;
 auto check=[&](bool ok,const char* message){ if(ok){++passed;std::cout<<"PASS: lifecycle "<<message<<'\n';}else{++failed;std::cerr<<"FAIL: lifecycle "<<message<<'\n';} };
 const std::filesystem::path dir=TestSupport::ScratchPath("rise-phase1-lifecycle");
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
 if(api)api->release();
 std::cout<<passed<<" passed, "<<failed<<" failed\n";return failed?1:0;
}
