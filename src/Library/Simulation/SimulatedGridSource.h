#ifndef RISE_SIMULATED_GRID_SOURCE_H
#define RISE_SIMULATED_GRID_SOURCE_H
#include "SimulatedMeshSource.h"
#include "SimulationGrid.h"
namespace RISE { namespace Simulation {
struct GridSourceOptions {
 std::string output, channel = "temperature";
 double timeOffset = 0, timeScale = 1;
 MeshEndPolicy end = MeshEndPolicy::Cache;
 MeshMissingPolicy missing = MeshMissingPolicy::Hold;
 bool predictive = false;
 // Decoder admission includes retained bytes and logical sparse expansion.
 std::size_t frameBudget = std::size_t(512) * 1024 * 1024;
};
struct GridFrameSample {
 bool missing = false;
 std::int64_t index = 0;
 std::string identity;
 GridChannel channel;
};
class GridCacheSource {
public:
 static bool Open(const std::filesystem::path&, const GridSourceOptions&, std::unique_ptr<GridCacheSource>&, std::string&);
 const GridSourceOptions& Options() const { return options_; }
 const CacheDescription& Description() const { return bound_->Description(); }
 const std::filesystem::path& Root() const { return root_; }
 std::int64_t BindIndex() const { return bindIndex_; }
 bool CurrentSnapshot(std::shared_ptr<const IReadOnlyCacheSnapshot>&, std::string&) const;
 bool Sample(double sceneTime, GridFrameSample&, std::string&) const;
private:
 FrameStatus ReadFrame(const IReadOnlyCacheSnapshot&, std::int64_t, GridChannel&, std::string&, std::string&) const;
 GridSourceOptions options_;
 std::filesystem::path root_;
 std::shared_ptr<const IReadOnlyCacheSnapshot> bound_;
 MeshEndPolicy end_ = MeshEndPolicy::Hold;
 std::int64_t bindIndex_ = 0;
};
double GridFrameSceneTime(const GridCacheSource&, std::int64_t);
} }
#endif
