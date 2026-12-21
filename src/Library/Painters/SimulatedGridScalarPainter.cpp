#include "pch.h"
#include "SimulatedGridScalarPainter.h"
#include "../Intersection/RayIntersectionGeometric.h"
#include "../Utilities/ExpressionMemo.h"
#include <cmath>
#include <cstring>
#include <limits>
using namespace RISE;
using namespace RISE::Implementation;
namespace {
double Value(const std::uint32_t bits) { float value;std::memcpy(&value,&bits,sizeof(value));return value; }
bool Invert(const std::array<double,16>& m,std::array<double,12>& result) {
 const long double a=m[0],b=m[1],c=m[2],d=m[4],e=m[5],f=m[6],g=m[8],h=m[9],i=m[10];
 const long double determinant=a*(e*i-f*h)-b*(d*i-f*g)+c*(d*h-e*g);
 if(determinant==0||!std::isfinite(determinant))return false;
 const long double inverse[9]={e*i-f*h,c*h-b*i,b*f-c*e,f*g-d*i,a*i-c*g,c*d-a*f,d*h-e*g,b*g-a*h,a*e-b*d};
 for(unsigned row=0;row<3;++row) {
  long double translation=0;
  for(unsigned column=0;column<3;++column) {
   const long double v=inverse[row*3+column]/determinant;
   result[row*4+column]=static_cast<double>(v);
   if(!std::isfinite(result[row*4+column]))return false;
   translation-=v*m[column*4+3];
  }
  result[row*4+3]=static_cast<double>(translation);
  if(!std::isfinite(result[row*4+3]))return false;
 }
 return true;
}
double Voxel(const Simulation::GridChannel& channel,const std::int64_t x,const std::int64_t y,const std::int64_t z) {
 const std::int64_t point[3]={x,y,z};
 for(const auto& block:channel.blocks) {
  std::uint64_t coordinate[3];bool inside=true;
  for(unsigned axis=0;axis<3;++axis) {
   const std::int64_t offset=point[axis]-block.origin[axis];
   if(offset<0||std::uint64_t(offset)>=block.dimensions[axis]){inside=false;break;}
   coordinate[axis]=std::uint64_t(offset);
  }
  if(!inside)continue;
  const std::size_t index=block.constant?0:std::size_t(coordinate[0]+block.dimensions[0]*(coordinate[1]+block.dimensions[1]*coordinate[2]));
  // Native grids preserve inactive nonbackground values: activity is
  // topology metadata, not a request to replace the stored scalar.
  return Value(block.values[index]);
 }
 return Value(channel.background[0]);
}
}
bool SimulatedGridScalarPainter::HasSamples() const { return state_&&state_->present; }
void SimulatedGridScalarPainter::ConfigureBinding(std::filesystem::path root,std::string simulation) {
 bindingRoot_=std::move(root);simulationName_=std::move(simulation);
}
SimulatedGridScalarPainter* SimulatedGridScalarPainter::CreateUnbound(const Simulation::GridSourceOptions& options) {
 return new SimulatedGridScalarPainter(options);
}
SimulatedGridScalarPainter* SimulatedGridScalarPainter::Create(const std::string& root,const Simulation::GridSourceOptions& options,std::string& error) {
 std::unique_ptr<Simulation::GridCacheSource> source;
 if(!Simulation::GridCacheSource::Open(root,options,source,error))return nullptr;
 auto* painter=CreateUnbound(options);
 if(!painter->RebindSource(source,error)){painter->release();return nullptr;}
 return painter;
}
bool SimulatedGridScalarPainter::RebindSource(std::unique_ptr<Simulation::GridCacheSource>& source,std::string& error) {
 std::lock_guard<std::mutex> lock(mutex_);
 if(leases_){error="mutation_frozen";return false;}
 if(!source){error="grid rebind requires a source";return false;}
 const auto previousState=state_;const auto previousOptions=options_;
 source_.swap(source);options_=source_->Options();
 // Empty is authored automatic selection, not the current resolved port.
 // Keep it so a later epoch can resolve its own sole grid output.
 if(previousOptions.output.empty())options_.output.clear();
 if(!Prepare(Simulation::GridFrameSceneTime(*source_,source_->BindIndex()),error,nullptr)) {
  source_.swap(source);options_=previousOptions;state_=previousState;return false;
 }
 // A source epoch can change without changing its first payload.
 ++generation_;
 return true;
}
bool SimulatedGridScalarPainter::UnbindSource(std::unique_ptr<Simulation::GridCacheSource>& previous,std::string& error) {
 std::lock_guard<std::mutex> lock(mutex_);
 if(leases_){error="mutation_frozen";return false;}
 previous=std::move(source_);
 if(state_){state_.reset();++generation_;ExpressionMemo::Invalidate();}
 return true;
}
bool SimulatedGridScalarPainter::Prepare(double time,std::string& error,std::function<void()>* rollback) {
 if(!source_){if(options_.predictive){error="predictive grid source is unbound";return false;}return true;}
 Simulation::GridFrameSample sample;
 if(!source_->Sample(time,sample,error))return false;
 if(sample.missing&&options_.missing==Simulation::MeshMissingPolicy::Hold)return true;
 if(state_&&state_->identity==sample.identity)return true;
 auto next=std::make_shared<State>();next->identity=sample.identity;next->present=!sample.missing;
 if(next->present) {
  next->channel=std::move(sample.channel);
  if(!Invert(next->channel.indexToWorld,next->worldToIndex)){error="grid affine inverse is not representable";return false;}
 }
 const auto previous=state_;state_=std::move(next);++generation_;ExpressionMemo::Invalidate();
 if(rollback)*rollback=[this,previous]() {std::lock_guard<std::mutex> lock(mutex_);state_=previous;++generation_;ExpressionMemo::Invalidate();};
 return true;
}
bool SimulatedGridScalarPainter::PrepareAssetForRender(const RenderTimeSupport& support,std::string& error,std::function<void()>* rollback) {
 std::lock_guard<std::mutex> lock(mutex_);
 if(leases_){error="mutation_frozen";return false;}
 if(!std::isfinite(support.nominal)||!std::isfinite(support.open)||!std::isfinite(support.close)||support.open>support.close) {
  error="simulated grid render time support is invalid";return false;
 }
 return Prepare(support.nominal,error,rollback);
}
bool SimulatedGridScalarPainter::AcquireAssetFreeze(std::string&) {
 std::lock_guard<std::mutex> lock(mutex_);
 if(!leases_)frozenGeneration_=generation_;
 ++leases_;return true;
}
bool SimulatedGridScalarPainter::ReleaseAssetFreeze(std::string& error) {
 std::lock_guard<std::mutex> lock(mutex_);
 if(!leases_){error="grid has no render freeze";return false;}
 --leases_;
 if(generation_!=frozenGeneration_){error="grid changed while frozen";return false;}
 return true;
}
ScalarTriple SimulatedGridScalarPainter::GetValuesAt(const RayIntersectionGeometric& hit) const {
 // Render freeze keeps this immutable state alive for all worker reads.
 const auto* state=state_.get();
 if(!state||!state->present)return ScalarTriple(0);
 const auto& m=state->worldToIndex;const auto& p=hit.ptIntersection;
 if(!std::isfinite(p.x)||!std::isfinite(p.y)||!std::isfinite(p.z))return ScalarTriple(Value(state->channel.background[0]));
 // A 2D floor/planar grid (dimensions[2]==1 with lateral extent) is sampled
 // bilinearly in (x,y) on its single z slice so 3D surface geometry above the
 // floor (char beds, coal chunks, logs on displaced terrain) reads the bed
 // value beneath it instead of blending to background across z.
 const bool planarZ=state->channel.dimensions[2]==1u&&
  (state->channel.dimensions[0]>1u||state->channel.dimensions[1]>1u);
 double coordinate[3];std::int64_t base[3];double weight[3];
 for(unsigned axis=0;axis<3;++axis) {
  if(planarZ&&axis==2) {
   base[2]=state->channel.origin[2];weight[2]=0.0;
   continue;
  }
  coordinate[axis]=m[axis*4]*p.x+m[axis*4+1]*p.y+m[axis*4+2]*p.z+m[axis*4+3];
  // Grid coordinates are int32; outside this guard every corner is background.
  if(!std::isfinite(coordinate[axis])||coordinate[axis]<double(std::numeric_limits<std::int32_t>::min())-1||
   coordinate[axis]>double(std::numeric_limits<std::int32_t>::max())+1)return ScalarTriple(Value(state->channel.background[0]));
  base[axis]=std::int64_t(std::floor(coordinate[axis]));weight[axis]=coordinate[axis]-double(base[axis]);
 }
 double value=0;
 const unsigned zCount=planarZ?1u:2u;
 for(unsigned z=0;z<zCount;++z)for(unsigned y=0;y<2;++y)for(unsigned x=0;x<2;++x)
  value+=(x?weight[0]:1-weight[0])*(y?weight[1]:1-weight[1])*(z?weight[2]:1-weight[2])*
   Voxel(state->channel,base[0]+x,base[1]+y,base[2]+z);
 return ScalarTriple(value);
}
