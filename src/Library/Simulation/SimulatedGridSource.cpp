#include "pch.h"
#include "SimulatedGridSource.h"
#include <algorithm>
#include <cmath>
#include <cstring>
namespace RISE { namespace Simulation {
namespace {
constexpr std::size_t ManifestBudget = std::size_t(64) << 20;
bool Fail(std::string& error, const std::string& message) { error=message; return false; }
const CacheOutput* Output(const CacheDescription& d,const std::string& name) {
 for(const auto& output:d.outputs) if(output.name==name) return &output;
 return nullptr;
}
bool Channel(const GridFrame& frame,const std::string& name,GridChannel& result,std::string& error) {
 for(const auto& channel:frame.channels) if(channel.name==name) {
  if(channel.components!=1) return Fail(error,"simulated grid scalar channel must have one component");
  const auto finite=[](std::uint32_t bits){float value;std::memcpy(&value,&bits,sizeof(value));return std::isfinite(value);};
  if(!finite(channel.background[0]))return Fail(error,"simulated grid scalar background is nonfinite");
  for(const auto& block:channel.blocks)for(const auto bits:block.values)
   if(!finite(bits))return Fail(error,"simulated grid scalar sample is nonfinite");
  result=channel; return true;
 }
 return Fail(error,"simulated grid has no channel `"+name+"`");
}
}
bool GridCacheSource::Open(const std::filesystem::path& root,const GridSourceOptions& supplied,
 std::unique_ptr<GridCacheSource>& out,std::string& error) {
 if(!std::isfinite(supplied.timeOffset)||!std::isfinite(supplied.timeScale)||supplied.timeScale==0)
  return Fail(error,"simulated grid time offset/scale must be finite and scale nonzero");
 if(supplied.channel.empty()) return Fail(error,"simulated grid requires a channel");
 std::unique_ptr<GridCacheSource> source(new GridCacheSource);
 source->root_=root; source->options_=supplied;
 auto snapshot=std::make_shared<CacheSnapshot>();
 if(!CacheSnapshot::Open(root,ManifestBudget,*snapshot,error)) return false;
 source->bound_=snapshot;
 const auto& d=snapshot->Description();
 if(source->options_.output.empty()) {
  std::vector<std::string> grids;
  for(const auto& output:d.outputs)if(output.type=="grid.v1")grids.push_back(output.name);
  if(std::find(grids.begin(),grids.end(),"volume")!=grids.end())source->options_.output="volume";
  else if(grids.size()==1)source->options_.output=grids.front();
  else return Fail(error,"simulated grid output is ambiguous; name a grid.v1 output");
 }
 const auto& options=source->options_;
 const auto* output=Output(d,options.output);
 if(!output||output->type!="grid.v1") return Fail(error,"simulation output is not grid.v1");
 if(!d.count||!(d.interval>0)||!std::isfinite(d.interval)) return Fail(error,"simulated grid has no frame support");
 source->end_=options.end==MeshEndPolicy::Cache?(d.hold?MeshEndPolicy::Hold:MeshEndPolicy::Error):options.end;
 if(options.predictive) {
  if(snapshot->Span(options.output).count!=d.count) return Fail(error,"predictive simulated grid requires every frame");
  IReadOnlyCacheSnapshot::Qualification qualification;
  qualification.snapshot=[&options](const IReadOnlyCacheSnapshot& s,std::string& e) {
   const auto* o=Output(s.Description(),options.output);
   return (o&&o->type=="grid.v1")||Fail(e,"predictive output is not grid.v1");
  };
  qualification.frame=[&options](const CacheEntry& entry,const Bytes& bytes,std::string& e) {
   if(entry.output!=options.output)return true;
   GridFrame frame; GridChannel channel;
   return DecodeGrid(bytes,options.frameBudget,frame,e)&&Channel(frame,options.channel,channel,e);
  };
  if(!snapshot->PreflightPredictive(d.key,qualification,options.frameBudget,error)) return false;
 }
 const auto span=snapshot->Span(options.output);
 if(!span.count) return Fail(error,"simulated grid has no frame yet");
 GridChannel channel; std::string digest;
 if(source->ReadFrame(*snapshot,span.first,channel,digest,error)!=FrameStatus::Ready)return false;
 source->bindIndex_=span.first;
 out=std::move(source); return true;
}
FrameStatus GridCacheSource::ReadFrame(const IReadOnlyCacheSnapshot& snapshot,const std::int64_t index,
 GridChannel& channel,std::string& digest,std::string& error) const {
 std::shared_ptr<const Bytes> bytes;
 const auto status=snapshot.Read(index,options_.output,options_.frameBudget,bytes,error);
 if(status!=FrameStatus::Ready)return status;
 GridFrame frame;
 if(!DecodeGrid(*bytes,options_.frameBudget,frame,error))return FrameStatus::Corrupt;
 if(!Channel(frame,options_.channel,channel,error))return FrameStatus::Unsupported;
 CacheEntry entry;
 if(!snapshot.FindEntry(index,options_.output,entry)) {error="grid frame has no identity";return FrameStatus::Corrupt;}
 digest=entry.digest; return FrameStatus::Ready;
}
bool GridCacheSource::CurrentSnapshot(std::shared_ptr<const IReadOnlyCacheSnapshot>& snapshot,std::string& error) const {
 if(bound_->Complete()||options_.predictive){snapshot=bound_;return true;}
 auto fresh=std::make_shared<CacheSnapshot>();
 if(!CacheSnapshot::Open(root_,ManifestBudget,*fresh,error))return false;
 if(!SameCacheBinding(fresh->Description(),bound_->Description()))return Fail(error,"simulation grid cache was replaced; rebind the source");
 snapshot=std::move(fresh);return true;
}
bool GridCacheSource::Sample(const double time,GridFrameSample& out,std::string& error) const {
 std::shared_ptr<const IReadOnlyCacheSnapshot> snapshot;
 if(!CurrentSnapshot(snapshot,error))return false;
 GridFrameSample sample;double offset=0;bool held=false;
 if(!MapCacheFrameTime(Description(),options_.timeOffset,options_.timeScale,end_,"simulated grid",time,0,
  sample.index,offset,held,error))return false;
 std::string digest;
 const auto status=ReadFrame(*snapshot,sample.index,sample.channel,digest,error);
 if(status==FrameStatus::Unavailable&&!snapshot->Complete()&&!options_.predictive) {
  sample.missing=true;sample.identity="missing|"+std::to_string(sample.index);error.clear();
 } else if(status!=FrameStatus::Ready)return Fail(error,"simulated grid frame refused: "+error);
 else sample.identity=Description().epoch+"|"+digest+"|"+options_.channel;
 out=std::move(sample);return true;
}
double GridFrameSceneTime(const GridCacheSource& source,const std::int64_t index) {
 const auto& d=source.Description();const auto& o=source.Options();
 const double simulationTime=d.startTime+double(index-d.firstIndex)*d.interval;
 return o.timeOffset+(d.sceneOrigin+(simulationTime-d.startTime)/d.timeScale)/o.timeScale;
}
} }
