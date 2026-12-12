#ifndef RISE_SIMULATED_GRID_SCALAR_PAINTER_H
#define RISE_SIMULATED_GRID_SCALAR_PAINTER_H
#include "../Interfaces/IScalarPainter.h"
#include "../Interfaces/IRenderPreparationController.h"
#include "../Utilities/Reference.h"
#include "../Simulation/SimulatedGridSource.h"
#include "../Utilities/GradedIndexMedium.h"
#include <mutex>
namespace RISE { namespace Implementation {
class SimulatedGridScalarPainter : public virtual IScalarPainter, public virtual Reference,
 public ITimeVaryingAssetProvider {
public:
 static SimulatedGridScalarPainter* Create(const std::string&, const Simulation::GridSourceOptions&, std::string&);
 static SimulatedGridScalarPainter* CreateUnbound(const Simulation::GridSourceOptions&);
 bool RebindSource(std::unique_ptr<Simulation::GridCacheSource>&, std::string&);
 bool UnbindSource(std::unique_ptr<Simulation::GridCacheSource>&, std::string&);
 void ConfigureBinding(std::filesystem::path root, std::string simulation);
 const std::filesystem::path& BindingRoot() const { return bindingRoot_; }
 const std::string& SimulationName() const { return simulationName_; }
 bool HasSamples() const;
 bool HasSource() const { return bool(source_); }
 const Simulation::GridCacheSource& Source() const { return *source_; }
 const Simulation::GridSourceOptions& Options() const { return options_; }
 std::uint64_t PortGeneration() const { return generation_; }
 ScalarTriple GetValuesAt(const RayIntersectionGeometric&) const override;
 bool IsWorldPositionField() const override { return true; }
 bool ReadsWorldPosition() const override { return true; }
 bool PrepareAssetForRender(const RenderTimeSupport&, std::string&, std::function<void()>*) override;
 bool AcquireAssetFreeze(std::string&) override;
 bool ReleaseAssetFreeze(std::string&) override;
protected:
 ~SimulatedGridScalarPainter() override = default;
private:
 explicit SimulatedGridScalarPainter(const Simulation::GridSourceOptions& options) : options_(options) {}
 struct State { std::array<double,12> worldToIndex{}; Simulation::GridChannel channel; std::string identity; bool present = false; };
 bool Prepare(double, std::string&, std::function<void()>*);
 GradedIndexDemand::Registration m_gradedDemand{true};
 std::filesystem::path bindingRoot_;
 std::string simulationName_;
 Simulation::GridSourceOptions options_;
 std::unique_ptr<Simulation::GridCacheSource> source_;
 std::shared_ptr<const State> state_;
 mutable std::mutex mutex_;
 unsigned leases_ = 0;
 std::uint64_t generation_ = 0, frozenGeneration_ = 0;
};
} }
#endif
