#include "../src/Library/Acceleration/BVH.h"
#include "../src/Library/Utilities/GeometricUtilities.h"
#include "../src/Library/Utilities/Reference.h"
#include "../src/Library/Geometry/SimulatedPointsGeometry.h"
#include "../src/Library/Simulation/SimulationCache.h"
#include "../src/Library/Simulation/SimulationPoints.h"
#include "../src/Library/Objects/Object.h"
#include "../src/Library/Utilities/IORStackSeeding.h"
#include "TestTempDir.h"
#include "../src/Library/Interfaces/IJobPriv.h"
#include "../src/Library/Interfaces/IScenePriv.h"
#include "../src/Library/Geometry/ClippedPlaneGeometry.h"
#include "../src/Library/Materials/PerfectRefractorMaterial.h"
#include "../src/Library/Painters/UniformColorPainter.h"
#include "../src/Library/Painters/UniformScalarPainter.h"
#include "../src/Library/Rendering/RayCaster.h"
#include "../src/Library/Shaders/StandardShader.h"
#include <thread>
#include <array>
#include <cstring>
#include <filesystem>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <vector>
using namespace RISE;
using namespace RISE::Implementation;
using namespace RISE::Simulation;
namespace RISE { bool RISE_CreateJobPriv(IJobPriv**); }
namespace {
unsigned passed=0,failed=0;
void Check(bool ok,const char* what) { if(ok) { ++passed;std::cout<<"PASS: "<<what<<'\n'; } else {++failed;std::cout<<"FAIL: "<<what<<'\n';} }
class Boxes final : public virtual TreeElementProcessor<std::uint32_t>, public virtual Reference {
public:
 std::vector<BoundingBox> boxes;
 void RayElementIntersection(RayIntersectionGeometric&,const std::uint32_t,const bool,const bool)const override{}
 void RayElementIntersection(RayIntersection&,const std::uint32_t,const bool,const bool,const bool)const override{}
 bool RayElementIntersection_IntersectionOnly(const Ray&,const Scalar,const std::uint32_t,const bool,const bool)const override{return false;}
 BoundingBox GetElementBoundingBox(const std::uint32_t i)const override{return boxes[i];}
 bool ElementBoxIntersection(const std::uint32_t i,const BoundingBox& b)const override{return boxes[i].DoIntersect(b);}
 char WhichSideofPlaneIsElement(const std::uint32_t i,const Plane& p)const override{return GeometricUtilities::WhichSideOfPlane(p,boxes[i]);}
 void SerializeElement(IWriteBuffer&,const std::uint32_t)const override{}
 void DeserializeElement(IReadBuffer&,std::uint32_t&)const override{}
};
class InspectBVH final : public BVH<std::uint32_t> {
public:
 InspectBVH(const Boxes& b,const std::vector<std::uint32_t>& p,bool parallel,unsigned leaf=4,bool cloud=false):BVH(b,p,BoundingBox(Point3(-1,-1,-1),Point3(1,1,1)),AccelerationConfig{leaf,32,1,1,false},BuildOptions{parallel,true,cloud}){}
 unsigned Depth()const {unsigned result=0;std::vector<std::pair<std::uint32_t,unsigned>> pending;if(!nodes.empty())pending.push_back({0,0});while(!pending.empty()){auto p=pending.back();pending.pop_back();result=std::max(result,p.second);const auto& n=nodes[p.first];if(n.primCount==0){if(n.firstPrimOrLeft+1>=nodes.size())return 1000;pending.push_back({n.firstPrimOrLeft,p.second+1});pending.push_back({n.firstPrimOrLeft+1,p.second+1});}}return result;}
 std::size_t Covered()const {std::size_t n=0;for(const auto& x:nodes)n+=x.primCount;return n;}
 bool Same(const InspectBVH& b)const {if(prims!=b.prims||nodes.size()!=b.nodes.size())return false;for(std::size_t i=0;i<nodes.size();++i){const auto& a=nodes[i];const auto& c=b.nodes[i];if(a.firstPrimOrLeft!=c.firstPrimOrLeft||a.primCount!=c.primCount||a.splitAxis!=c.splitAxis)return false;for(unsigned k=0;k<3;++k)if(a.bboxMin[k]!=c.bboxMin[k]||a.bboxMax[k]!=c.bboxMax[k])return false;}return true;}
};
void BVHGates() {
	// For ordinary geometry a split that intersects every primitive
	// from both children costs more than intersecting the leaf directly.
	Boxes overlapping;
	std::vector<std::uint32_t> order;
	for( unsigned i = 0; i < 16; ++i ) {
		order.push_back(i);
		overlapping.boxes.emplace_back(Point3(-1,-1,-1), Point3(1 + i*0.0001,1,1));
	}
	auto* leaf = new InspectBVH(overlapping, order, false);
	Check(leaf->numNodes() == 1 && leaf->Covered() == order.size(), "ordinary BVH respects SAH leaf");
	leaf->release();
	auto* cloud = new InspectBVH(overlapping, order, true, 4, true);
	Check(cloud->numNodes() > 1 && cloud->Covered() == order.size(), "particle query BVH keeps its bounded leaves");
	cloud->release();
	// An isolated floor is a useful SAH split even at < 1/32 of the input.
	Boxes floor;
	order.clear();
	floor.boxes.emplace_back(Point3(-100,-100,-100), Point3(-99,-99,-99));
	for( unsigned i = 0; i < 128; ++i ) {
		order.push_back(i);
		if( i ) floor.boxes.emplace_back(Point3(0,0,0), Point3(1,1,1));
	}
	auto* isolated = new InspectBVH(floor, order, false);
	Check(isolated->numNodes() == 3 && isolated->Covered() == order.size(), "ordinary BVH preserves profitable outlier split");
	isolated->release();
	// Count the extra signed-distance query directly. The classic path
	// uses facing / crossing parity, even while another cloud is live.
	struct Ordinary : Object {
		mutable unsigned calls = 0;
		bool SignedDistanceLower(const Point3&, Scalar, Scalar& distance, bool& exact) const override
		{
			++calls;
			distance = -1;
			exact = true;
			return true;
		}
	};
	auto* plain = new Ordinary;
	const Point3 origin(0,0,0);
	const Vector3 direction(1,0,0);
	IORStackSeeding::ObjectEnclosesCrossing(plain,origin,direction);
	IORStackSeeding::ClosedObjectEnclosesCrossing(plain,origin,direction);
	Check(plain->calls == 0, "ordinary crossing probes bypass simulated-points distance shortcut");
	plain->release();
 Check(GlobalThreadPool().NumWorkers()>1,"D-BVH parallel fixture has multiple workers");
 Boxes b;const std::size_t n=70001;b.boxes.assign(n,BoundingBox(Point3(-1,-1,-1),Point3(1,1,1)));std::vector<std::uint32_t> ids(n);for(std::size_t i=0;i<n;++i)ids[i]=std::uint32_t(i);
 auto* s=new InspectBVH(b,ids,false);auto* p=new InspectBVH(b,ids,true);
 Check(s->Covered()==n,"D-BVH co-located >65536 retains every primitive");Check(s->Depth()<=48,"D-BVH co-located depth bounded");Check(s->Same(*p),"D-BVH co-located serial/parallel bit identity");s->release();p->release();
 // A geometric tail whose successive groups each retain >1/32 of the
 // remaining count avoids the extreme-peel fallback until root depth 28.
 Boxes tail;std::vector<std::uint32_t> tailIds(100000);tail.boxes.resize(tailIds.size());unsigned cursor=0;
 for(unsigned group=0;group<120;++group){unsigned count=(unsigned(tailIds.size())-cursor+24)/25;double x=std::ldexp(1.0,120-int(group));while(count-- && cursor<tailIds.size()){tailIds[cursor]=cursor;tail.boxes[cursor++]=BoundingBox(Point3(x,-1,-1),Point3(x,1,1));}}
 while(cursor<tailIds.size()){tailIds[cursor]=cursor;tail.boxes[cursor++]=BoundingBox(Point3(0,-1,-1),Point3(0,1,1));}
 auto* ts=new InspectBVH(tail,tailIds,false);auto* tp=new InspectBVH(tail,tailIds,true);Check(ts->Same(*tp),"D-BVH root depth is preserved in geometric-tail parallel subtrees");Check(ts->Depth()<=48,"D-BVH geometric-tail root depth bounded");ts->release();tp->release();
 s=new InspectBVH(b,ids,false,100000);Check(s->Covered()==n,"D-BVH oversized leaf cap cannot truncate uint16 count");s->release();
 const std::size_t large=1000000;b.boxes.resize(large);ids.resize(large);
 for(std::size_t i=0;i<large;++i){ids[i]=std::uint32_t(i);const double x=i<large-100? double(i%1000)*1e-4:std::ldexp(1.0,int(i-(large-100))-50);b.boxes[i]=BoundingBox(Point3(x-1e-6,-1e-6,-1e-6),Point3(x+1e-6,1e-6,1e-6));}
 s=new InspectBVH(b,ids,false);p=new InspectBVH(b,ids,true);
 Check(s->Covered()==large,"D-BVH million-point outlier cloud retains every primitive");Check(s->Depth()<=48,"D-BVH million-point outlier depth bounded");Check(s->Same(*p),"D-BVH million-point root-depth serial/parallel bit identity");s->release();p->release();
}
void QueryGates() {
 Boxes boxes;std::vector<std::uint32_t> ids(4096);for(unsigned i=0;i<ids.size();++i){ids[i]=i;boxes.boxes.push_back(BoundingBox(Point3(i*4.0-1,-1,-1),Point3(i*4.0+1,1,1)));}
 auto* tree=new InspectBVH(boxes,ids,false);unsigned visits=0;bool saw=false;
 tree->ForEachPointOverlap(Point3(1.25,0,0),.25,[&](std::uint32_t i){++visits;saw|=i==0;return true;});Check(saw&&visits<=4,"D-BVH padded point query covers boundary with bounded candidate work");
 Scalar bound=2;visits=0;tree->ForEachRayIntervalOverlap(Ray(Point3(0,2,0),Vector3(1,1e-310,0)),0,bound,[&](std::uint32_t){++visits;return true;});Check(visits==0,"D-BVH near-zero parallel slab rejects outside ray without overflow");
 Scalar nearest=RISE_INFINITY;visits=0;tree->ForEachSignedDistanceCandidate(Point3(4000.5,0,0),nearest,[&](std::uint32_t i){++visits;nearest=std::min(nearest,std::fabs(4000.5-i*4.0)-1);});Check(nearest==-.5&&visits<=4,"D-BVH signed-distance traversal prunes disjoint subtrees");
 visits=0;bound=RISE_INFINITY;const bool complete=tree->ForEachRayIntervalOverlap(Ray(Point3(-2,0,0),Vector3(1,0,0)),0,bound,[&](std::uint32_t){++visits;return false;});Check(!complete&&visits==1,"D-BVH visitor early stop is respected");tree->release();
}
std::uint32_t Bits(double x){float f=float(x);std::uint32_t b;std::memcpy(&b,&f,4);return b;}
SimulatedPointsGeometry* Cloud(const std::filesystem::path& root,double x,unsigned count=3,double spacing=1.5e-6,bool outlier=false,double outlierRadius=1e-6) {
 CacheDescription d;d.key=std::string(64,'1');d.epoch=std::string(64,'2');d.producer="d-multiscale-test";d.producerVersion="1";d.count=1;d.interval=1;d.fidelity="preview";
 d.outputs={{"particles",PointsCodec,{{"position","m","f32x3"},{"radius","m","f32"}}}};
 PointsFrame f;for(unsigned i=0;i<count;++i){f.positions.insert(f.positions.end(),{Bits(x),Bits(0),Bits(outlier && i+1==count ? 1e12 : i*spacing)});f.radii.push_back(Bits(outlier && i+1==count ? outlierRadius : 1e-6));}
 constexpr std::size_t budget=1024*1024;CacheWriter w;Bytes bytes;std::string error;
 bool ok=w.Begin(root,d,"",false,budget,error)&&EncodePoints(f,budget,bytes,error)&&w.Append(0,"particles",0,bytes,error)&&w.Seal(error);
 Check(ok,"D-points cache fixture");if(!ok){std::cout<<error<<'\n';return nullptr;}
 SimulatedPointsGeometry::Options o;o.motionBlur=false;o.source.output="particles";auto* g=SimulatedPointsGeometry::Create(root.string(),o,error);Check(g!=nullptr,"D-points fixture binds");if(!g)std::cout<<error<<'\n';return g;
}
void PointGates(){
 const auto root=std::filesystem::path(TestSupport::ScratchTestRoot("rise-multiscale-"));std::filesystem::create_directories(root);
 for(unsigned j=0;j<2;++j){const double x=j?100:0;auto* g=Cloud(root/std::to_string(j),x);if(!g)continue;
  const double r=g->Radius(0),exit=g->Centre(2).z+g->Radius(2);
  RayIntersectionGeometric hit(Ray(Point3(x,0,0),Vector3(0,0,1)),nullRasterizerState);g->IntersectRay(hit,true,true,true);
  Check(hit.bHit && std::fabs(hit.range-exit)<1e-18,"D-points micron union exits the third sphere at 0/100m");
  Check(hit.bHit && hit.vNormal.z>0.999999,"D-points exit has outward normal");
  RayIntersectionGeometric entry(Ray(Point3(x,0,-5e-6),Vector3(0,0,1)),nullRasterizerState);g->IntersectRay(entry,true,true,true);
  Check(entry.bHit && std::fabs(entry.range-(5e-6-r))<1e-18,"D-points micron external entry at 0/100m");
  Check(entry.bHit && std::fabs(entry.range2-(5e-6+exit))<1e-18,"D-points external range2 spans union");
  Scalar sd=0;bool exact=true;bool found=g->SignedDistanceLower(Point3(x,0,0),1,sd,exact);
  Check(found && sd==-r && !exact,"D-points signed distance preserves inside sign without claiming overlap exactness");
  const Point3 grazing(x+r-1e-12,0,0);RayIntersectionGeometric outward(Ray(grazing,Vector3(1e-5,1,0)),nullRasterizerState);g->IntersectRay(outward,true,true,true);
  Check(!outward.bHit,"D-points radial self band suppresses grazing outward self root");
  auto* object=new Object(g);object->SetStretch(Vector3(2,3,4));object->FinalizeTransformations();
  RayIntersection posed(Ray(Point3(2*x,0,0),Vector3(0,0,1)),nullRasterizerState);object->IntersectRay(posed,1,true,true,true);
  Check(posed.geometric.bHit && std::fabs(posed.geometric.surfaceRange-4*exit)<1e-15,"D-points anisotropic object union exit");
  Check(IORStackSeeding::ObjectEnclosesCrossing(object,Point3(2*x,0,0),Vector3(0,0,1)),"D-points enclosing crossing uses signed query before large offsets");
  Check(IORStackSeeding::ClosedObjectEnclosesCrossing(object,Point3(2*x,0,0),Vector3(0,0,1)),"D-points closed enclosing crossing uses signed query");
  std::array<double,256> serial{},parallel{};
  auto evaluate=[&](unsigned i){RayIntersectionGeometric q(Ray(Point3(x,0,-5e-6),Vector3((int(i%5)-2)*.01,0,1)),nullRasterizerState);g->IntersectRay(q,true,true,true);return q.bHit?q.range:0;};
  for(unsigned i=0;i<serial.size();++i)serial[i]=evaluate(i);
  std::vector<std::thread> workers;for(unsigned lane=0;lane<8;++lane)workers.emplace_back([&,lane](){for(unsigned i=lane;i<parallel.size();i+=8)parallel[i]=evaluate(i);});for(auto& worker:workers)worker.join();
  Check(std::memcmp(serial.data(),parallel.data(),sizeof(serial))==0,"D-points one-vs-eight thread query bit identity");
  object->release();g->release();
 }
 std::filesystem::remove_all(root);
}

PerfectRefractorMaterial* Glass(double n) {
 auto* white=new UniformColorPainter(RISEPel(1,1,1));auto* ior=new UniformScalarPainter(n);
 auto* mat=new PerfectRefractorMaterial(*white,*ior);white->release();ior->release();return mat;
}
void SeedGates() {
 const auto root=std::filesystem::path(TestSupport::ScratchTestRoot("rise-multiscale-seed-"));std::filesystem::create_directories(root);
 for(unsigned translated=0;translated<2;++translated)for(unsigned remote=0;remote<3;++remote){
  const double x=translated?100:0;auto* cloud=Cloud(root/(std::to_string(translated)+std::to_string(remote)),x,300,3e-6,remote!=0,remote==2?1e10:1e-6);if(!cloud)continue;
  IJobPriv* job=nullptr;Check(RISE_CreateJobPriv(&job)&&job,"D-seed scene fixture");if(!job){cloud->release();continue;}
  auto* glass=Glass(1.5);auto* object=new Object(cloud);object->AssignMaterial(*glass);object->FinalizeTransformations();job->GetObjects()->AddItem(object,"cloud");
  IORStack stack(1);IORStackSeeding::SeedFromPoint(stack,Point3(x,0,0),*job->GetScene());
  Check(stack.Depth()==2 && stack.topObject()==object && stack.top()==1.5,"D-seed dense disjoint micron cloud at 0/100m including distant outlier");
  RayIntersectionGeometric frontOnly(Ray(Point3(x,0,0),Vector3(0,0,1)),nullRasterizerState);cloud->IntersectRay(frontOnly,true,false,true);Check(frontOnly.bHit && std::fabs(frontOnly.range-(cloud->Centre(1).z-cloud->Radius(1)))<1e-18,"D-points front-only ray inside one component reaches next disjoint component");
  IORStack outside(1);IORStackSeeding::SeedFromPoint(outside,Point3(x,0,1.5e-6),*job->GetScene());Check(outside.Depth()==1,"D-seed disjoint cloud gap remains air");
  IORStackSeeding::ProbeEntry entries[8];const auto count=IORStackSeeding::TallyProbe(job->GetObjects(),Point3(x,0,0),Vector3(0,0,1),entries,0,8);
  Check(count==1 && entries[0].pObj==object && std::fabs(entries[0].firstExitDist-cloud->Radius(0))<1e-18,"D-seed firstExitDist is containing component exit, not cloud bounds");
  // A NEE segment whose light remains inside the droplet must agree with
  // an ordinary segment query, without treating another droplet as its exit.
  auto* shader=new StandardShader(std::vector<IShaderOp*>());auto* caster=new RayCaster(false,8,*shader,false);caster->AttachScene(job->GetScene());
  RISEPel trans;const bool blocked=caster->CastShadowRayTransmittance(Ray(Point3(x,0,0),Vector3(0,0,1)),0.5e-6,false,0,trans);
  Check(!blocked && trans.r==1 && trans.g==1 && trans.b==1 && !cloud->IntersectRay_IntersectionOnly(Ray(Point3(x,0,0),Vector3(0,0,1)),0.5e-6,true,true),"D-seed intra-droplet NEE agrees with clear union segment");caster->release();shader->release();
  auto* large=new Object(cloud);large->AssignMaterial(*glass);large->SetStretch(Vector3(1000000,1000000,1000000));large->SetPosition(Point3(x-1000000*x,0,0));large->FinalizeTransformations();job->GetObjects()->AddItem(large,"large");
  IORStack nested(1);IORStackSeeding::SeedFromPoint(nested,Point3(x,0,0),*job->GetScene());std::vector<const IObject*> nesting;nested.AppendObjectStack(nesting);Check(nesting.size()==2 && nesting[0]==large && nesting[1]==object,"D-seed clouds order by physical firstExitDist despite equal walk step");job->GetObjects()->RemoveItem("large");large->release();
  // The sheet is flush within the coplanar band, just beyond the first
  // component's exit. Distant components cannot change its nesting order.
  const double z=cloud->Radius(0)+1e-12;const Point3 corners[4]={Point3(x-.01,-.01,z),Point3(x+.01,-.01,z),Point3(x+.01,.01,z),Point3(x-.01,.01,z)};
  auto* plane=new ClippedPlaneGeometry(corners,true);auto* sheet=new Object(plane);auto* outer=Glass(1.33);sheet->AssignMaterial(*outer);sheet->FinalizeTransformations();job->GetObjects()->AddItem(sheet,"sheet");
  IORStack layered(1);IORStackSeeding::SeedFromPoint(layered,Point3(x,0,0),*job->GetScene());std::vector<const IObject*> objects;layered.AppendObjectStack(objects);
  Check(objects.size()==2 && objects[0]==sheet && objects[1]==object && layered.top()==1.5,"D-seed flush sheet ordered outside containing micron component");
  RayIntersection skip(Ray(Point3(x,0,-1e-5),Vector3(0,0,1)),nullRasterizerState);skip.geometric.bSkipSimulatedPoints=true;job->GetObjects()->IntersectRay(skip,true,true,false);Check(skip.geometric.bHit && skip.pObject==sheet,"D-seed ObjectManager linear skip preserves sheet");
  for(unsigned i=0;i<32;++i){auto* filler=new Object(cloud);filler->AssignMaterial(*glass);filler->SetPosition(Point3(10+i,0,0));filler->FinalizeTransformations();job->GetObjects()->AddItem(filler,("filler"+std::to_string(i)).c_str());filler->release();}
  job->GetObjects()->InvalidateSpatialStructure();job->GetObjects()->PrepareForRendering();RayIntersection accelerated(Ray(Point3(x,0,-1e-5),Vector3(0,0,1)),nullRasterizerState);accelerated.geometric.PropagateCastInputs(skip.geometric);job->GetObjects()->IntersectRay(accelerated,true,true,false);Check(accelerated.geometric.bHit && accelerated.pObject==sheet,"D-seed ObjectManager BVH skip preserves sheet and cast flag");
  sheet->release();plane->release();outer->release();object->release();glass->release();cloud->release();job->release();
 }
 std::filesystem::remove_all(root);
}
}
int main(){BVHGates();QueryGates();PointGates();SeedGates();std::cout<<passed<<" passed, "<<failed<<" failed\n";return failed?1:0;}
