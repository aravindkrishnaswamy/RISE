#include "../src/Library/Simulation/Parcels/ParcelDeposition.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <iostream>
#include <limits>
#include <string>

using namespace RISE::Simulation::Parcels;
namespace {
unsigned checks=0,failures=0;
void Check(bool ok,const std::string& name) {++checks;if(!ok){++failures;std::cerr<<"FAIL: "<<name<<'\n';}}
bool Near(double a,double b,double relative=2e-13,double absolute=1e-30) {return std::fabs(a-b)<=absolute+relative*std::max(std::fabs(a),std::fabs(b));}
ParcelState One(const Vec3& position) { ParcelState s;Parcel p;p.position=position;p.mass=1;p.multiplicity=1;std::string e;Check(s.Append(p,e),"test parcel append");return s; }
void CSR() {
 std::string e;GridDomain d;d.dimensions={{2,2,2}};d.cellWidth=1;
 auto s=One({{0.25,0.5,0.75}});DepositionCSR csr;
 Check(BuildDepositionCSR(d,s,csr,e),"interior CIC builds: "+e);
 Check(csr.pairs.size()==8 && csr.offsets.size()==9 && csr.stencils.size()==1,"interior CIC has eight unique targets");
 if(csr.stencils.size()==1) {
  double sum=0;for(unsigned i=0;i<csr.stencils[0].count;++i){const auto c=csr.stencils[0].entries[i];sum+=c.weight;
   const double expected=(c.cell%2?0.25:0.75)*((c.cell/2)%2?0.5:0.5)*((c.cell/4)%2?0.75:0.25);
   Check(Near(c.weight,expected),"CIC trilinear analytic weight");}
  Check(sum==1,"CIC weights sum to exactly one");
 }
 s=One({{-1e100,-3,-2}});Check(BuildDepositionCSR(d,s,csr,e),"outside corner clamps without integer overflow");
 Check(csr.pairs.size()==1 && csr.pairs[0].cell==0 && csr.stencils[0].entries[0].weight==1,"boundary corner is deduplicated once");
 d.dimensions={{1,2,1}};s=One({{0.2,0.25,0.8}});Check(BuildDepositionCSR(d,s,csr,e),"thin-domain CIC builds");
 Check(csr.pairs.size()==2,"thin-domain octants deduplicate to two targets");
 if(csr.pairs.size()==2) Check(csr.stencils[0].entries[0].weight==0.75 && csr.stencils[0].entries[1].weight==0.25,"thin-domain clamped weights add before CSR");
 Parcel p;p.position={{0,0.75,0}};p.mass=1;Check(s.Append(p,e),"second parcel append");
 Check(BuildDepositionCSR(d,s,csr,e),"multi-parcel CSR builds");
 Check(csr.pairs.size()==4 && csr.pairs[0].parcel==0 && csr.pairs[1].parcel==1 && csr.pairs[2].parcel==0 && csr.pairs[3].parcel==1,"CSR fixed cell then ID order");
 const auto oldPairs=csr.pairs;d.dimensions[1]=0;
 Check(!BuildDepositionCSR(d,s,csr,e),"zero dimension fails closed");
 Check(csr.pairs.size()==oldPairs.size(),"failed CSR build leaves destination intact");
 d.dimensions={{UINT32_MAX,2,1}};Check(!BuildDepositionCSR(d,s,csr,e),"cell-index overflow refused before allocation");
 d.dimensions={{1,2,1}};s.ids[1]=s.ids[0];Check(!BuildDepositionCSR(d,s,csr,e),"duplicate parcel IDs refused");
 s.ids[1]=1;s.position[0].pop_back();Check(!BuildDepositionCSR(d,s,csr,e),"malformed SoA refused before indexing");
}
void Momentum() {
 MediumSample gas;gas.gravity={{0,0,-9.80665}};Parcel p;p.mass=1.0e-12;
 const double radius=1e-6,liquidDensity=1000,mu=1.846e-5;
 const double tau=2*liquidDensity*radius*radius/(9*mu),dt=0.01,x=dt/tau;
 const DragFactors drag{-std::expm1(-x),1+std::expm1(-x)/x};
 for(unsigned i=0;i<100;++i){Vec3 impulse{{0,0,p.mass*gas.gravity[2]*dt}};const auto m=CommitParcelMomentum(p,p.mass,gas,dt,drag,1,impulse);for(unsigned a=0;a<3;++a)p.velocity[a]=m[a]/p.mass;}
 const double terminal=gas.gravity[2]*tau;
 Check(std::fabs(p.velocity[2]/terminal-1)<0.02,"fine-mist Stokes settling less than 2 percent error");
 Check(Near(p.velocity[2],terminal,2e-12),"stiff drag retains exact gravity attenuation");
 p.mass=1;p.velocity={{10,0,0}};gas.velocity={{0,0,0}};gas.gravity={{0,0,0}};
 const auto burnt=CommitParcelMomentum(p,0,gas,1,DragFactors{1,1},0.5,Vec3{});
 Check(burnt==Vec3{},"burnout momentum is exactly zero");
 // One cell, gas mass 3, initial drop mass 1, condensed mass 1: gas remaining mass 2.
 // Phi=max(1,2)/2=1 -> theta=1/2; both phases finish at 10/(1+3)=2.5 m/s.
 const auto condensed=CommitParcelMomentum(p,2,gas,1,DragFactors{1,1},0.5,Vec3{});
 const double gasAfter=-((condensed[0]-10)/2);
 Check(condensed[0]/2==2.5 && gasAfter==2.5,"endpoint-weighted condensation reaches inelastic equilibrium without overshoot");
 for(unsigned k=0;k<=100;++k) {
  const double e1=k/100.0,theta=1/(1+e1);
  const auto m=CommitParcelMomentum(p,2,gas,1,DragFactors{e1,0},theta,Vec3{});
  const double vg=-(m[0]-10)/2;
  Check(m[0]/2>=vg && vg>=0 && m[0]/2<=10,"condensation drag monotonicity for every sampled E1");
 }
}
}
int main(){CSR();Momentum();std::cout<<"ParcelDepositionTest: "<<(checks-failures)<<" passed, "<<failures<<" failed\n";return failures?1:0;}
