#include "../src/Library/Acceleration/BVH.h"
#include "../src/Library/Utilities/GeometricUtilities.h"
#include "../src/Library/Utilities/Reference.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <vector>
using namespace RISE;
using namespace RISE::Implementation;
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
 InspectBVH(const Boxes& b,const std::vector<std::uint32_t>& p,bool parallel,unsigned leaf=4):BVH(b,p,BoundingBox(Point3(-1,-1,-1),Point3(1,1,1)),AccelerationConfig{leaf,32,1,1,false},BuildOptions{parallel,true}){}
 unsigned Depth()const {unsigned result=0;std::vector<std::pair<std::uint32_t,unsigned>> pending;if(!nodes.empty())pending.push_back({0,0});while(!pending.empty()){auto p=pending.back();pending.pop_back();result=std::max(result,p.second);const auto& n=nodes[p.first];if(n.primCount==0){if(n.firstPrimOrLeft+1>=nodes.size())return 1000;pending.push_back({n.firstPrimOrLeft,p.second+1});pending.push_back({n.firstPrimOrLeft+1,p.second+1});}}return result;}
 std::size_t Covered()const {std::size_t n=0;for(const auto& x:nodes)n+=x.primCount;return n;}
 bool Same(const InspectBVH& b)const {if(prims!=b.prims||nodes.size()!=b.nodes.size())return false;for(std::size_t i=0;i<nodes.size();++i){const auto& a=nodes[i];const auto& c=b.nodes[i];if(a.firstPrimOrLeft!=c.firstPrimOrLeft||a.primCount!=c.primCount||a.splitAxis!=c.splitAxis)return false;for(unsigned k=0;k<3;++k)if(a.bboxMin[k]!=c.bboxMin[k]||a.bboxMax[k]!=c.bboxMax[k])return false;}return true;}
};
void BVHGates() {
 Boxes b;const std::size_t n=70001;b.boxes.assign(n,BoundingBox(Point3(-1,-1,-1),Point3(1,1,1)));std::vector<std::uint32_t> ids(n);for(std::size_t i=0;i<n;++i)ids[i]=std::uint32_t(i);
 auto* s=new InspectBVH(b,ids,false);auto* p=new InspectBVH(b,ids,true);
 Check(s->Covered()==n,"D-BVH co-located >65536 retains every primitive");Check(s->Depth()<=48,"D-BVH co-located depth bounded");Check(s->Same(*p),"D-BVH co-located serial/parallel bit identity");s->release();p->release();
 s=new InspectBVH(b,ids,false,100000);Check(s->Covered()==n,"D-BVH oversized leaf cap cannot truncate uint16 count");s->release();
 const std::size_t large=1000000;b.boxes.resize(large);ids.resize(large);
 for(std::size_t i=0;i<large;++i){ids[i]=std::uint32_t(i);const double x=i<large-100? double(i%1000)*1e-4:std::ldexp(1.0,int(i-(large-100))-50);b.boxes[i]=BoundingBox(Point3(x-1e-6,-1e-6,-1e-6),Point3(x+1e-6,1e-6,1e-6));}
 s=new InspectBVH(b,ids,false);p=new InspectBVH(b,ids,true);
 Check(s->Covered()==large,"D-BVH million-point outlier cloud retains every primitive");Check(s->Depth()<=48,"D-BVH million-point outlier depth bounded");Check(s->Same(*p),"D-BVH million-point root-depth serial/parallel bit identity");s->release();p->release();
}
}
int main(){BVHGates();std::cout<<passed<<" passed, "<<failed<<" failed\n";return failed?1:0;}
