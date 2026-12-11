#include "ParcelDeposition.h"
#include <algorithm>
#include <cmath>
#include <limits>

namespace RISE { namespace Simulation { namespace Parcels {
namespace {
bool DomainCells(const GridDomain& domain,std::size_t& cells,std::string& error)
{
 if(!(domain.cellWidth>0) || !std::isfinite(domain.cellWidth)) {error="parcel grid cell width must be finite and positive";return false;}
 cells=1;
 for(unsigned a=0;a<3;++a) {
  if(!std::isfinite(domain.origin[a]) || domain.dimensions[a]==0 ||
   cells>std::numeric_limits<std::uint32_t>::max()/domain.dimensions[a]) {
   error="parcel grid domain is invalid or exceeds 32-bit cell indices";return false;
  }
  cells*=domain.dimensions[a];
 }
 return true;
}
bool ValidState(const ParcelState& state,std::string& error)
{
 const auto n=state.Size();
 if(n>std::numeric_limits<std::uint32_t>::max() || state.mass.size()!=n ||
  state.specificEnthalpy.size()!=n || state.multiplicity.size()!=n) {error="parcel SoA sizes do not match";return false;}
 for(unsigned a=0;a<3;++a) if(state.position[a].size()!=n || state.velocity[a].size()!=n) {error="parcel vector SoA sizes do not match";return false;}
 for(std::size_t i=0;i<n;++i) {
  if((i && state.ids[i]<=state.ids[i-1]) || !std::isfinite(state.mass[i]) || state.mass[i]<0 ||
   !std::isfinite(state.specificEnthalpy[i]) || !std::isfinite(state.multiplicity[i]) || state.multiplicity[i]<1) {
   error="parcel state requires ordered unique IDs, nonnegative finite mass and multiplicity at least one";return false;
  }
  for(unsigned a=0;a<3;++a) if(!std::isfinite(state.position[a][i]) || !std::isfinite(state.velocity[a][i])) {
   error="parcel position and velocity must be finite";return false;
  }
 }
 return true;
}
}

bool BuildDepositionCSR(const GridDomain& domain,const ParcelState& state,DepositionCSR& out,std::string& error)
{
 std::size_t cells=0;
 if(!DomainCells(domain,cells,error) || !ValidState(state,error)) return false;
 DepositionCSR candidate;
 candidate.stencils.resize(state.Size());
 candidate.offsets.assign(cells+1,0);
 for(std::size_t p=0;p<state.Size();++p) {
  if(state.mass[p]==0) continue;
  std::array<std::uint32_t,3> lo{},hi{};Vec3 fraction{};
  for(unsigned a=0;a<3;++a) {
   const double coordinate=(state.position[a][p]-domain.origin[a])/domain.cellWidth;
   if(!std::isfinite(coordinate)) {error="parcel grid coordinate overflow";return false;}
   const double clamped=std::clamp(coordinate,0.0,double(domain.dimensions[a]-1));
   lo[a]=static_cast<std::uint32_t>(std::floor(clamped));
   hi[a]=std::min(lo[a]+1,domain.dimensions[a]-1);
   fraction[a]=clamped-lo[a];
  }
  auto& stencil=candidate.stencils[p];
  for(unsigned octant=0;octant<8;++octant) {
   std::array<std::uint32_t,3> index{};double w=1;
   for(unsigned a=0;a<3;++a) {const bool high=(octant&(1u<<a))!=0;index[a]=high?hi[a]:lo[a];w*=high?fraction[a]:1-fraction[a];}
   if(w==0) continue;
   const auto cell=static_cast<std::uint32_t>(index[0]+std::size_t(domain.dimensions[0])*(index[1]+std::size_t(domain.dimensions[1])*index[2]));
   unsigned j=0;while(j<stencil.count && stencil.entries[j].cell!=cell) ++j;
   if(j==stencil.count) {stencil.entries[j].cell=cell;++stencil.count;}
   stencil.entries[j].weight+=w;
  }
  std::sort(stencil.entries.begin(),stencil.entries.begin()+stencil.count,[](const CellWeight& a,const CellWeight& b){return a.cell<b.cell;});
  double sum=0;unsigned largest=0;
  for(unsigned j=0;j<stencil.count;++j) {sum+=stencil.entries[j].weight;if(stencil.entries[j].weight>stencil.entries[largest].weight)largest=j;}
  // Correct only the accumulation roundoff; no duplicate octant enters the CSR.
  stencil.entries[largest].weight+=1-sum;
  for(unsigned j=0;j<stencil.count;++j) {
   candidate.pairs.push_back({stencil.entries[j].cell,static_cast<std::uint32_t>(p)});
   ++candidate.offsets[std::size_t(stencil.entries[j].cell)+1];
  }
 }
 std::sort(candidate.pairs.begin(),candidate.pairs.end(),[](const CellParcelPair& a,const CellParcelPair& b){return a.cell<b.cell || (a.cell==b.cell && a.parcel<b.parcel);});
 for(std::size_t c=1;c<candidate.offsets.size();++c)candidate.offsets[c]+=candidate.offsets[c-1];
 out=std::move(candidate);return true;
}

Vec3 CommitParcelMomentum(const Parcel& before,double finalMass,const MediumSample& medium,double dt,
 const DragFactors& drag,double momentumTheta,const Vec3& gravityImpulse)
{
 Vec3 result{};
 if(finalMass==0) return result;
 const double alpha=momentumTheta*drag.phi2;
 const double remaining=1-alpha;
 for(unsigned a=0;a<3;++a) {
  const double relaxed=before.velocity[a]+momentumTheta*(medium.velocity[a]-before.velocity[a])*drag.e1;
  if(finalMass<=before.mass) result[a]=finalMass*(relaxed+remaining*medium.gravity[a]*dt);
  else result[a]=before.mass*relaxed+(finalMass-before.mass)*medium.velocity[a]+
   remaining*(remaining*gravityImpulse[a]+alpha*finalMass*medium.gravity[a]*dt);
 }
 return result;
}
} } }
