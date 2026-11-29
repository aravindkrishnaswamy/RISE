//////////////////////////////////////////////////////////////////////
//
//  RoughDielectricSuiteTest.cpp
//  Consolidated rough dielectric kernel, energy conservation, and material tests.
//
//////////////////////////////////////////////////////////////////////

#include <cstdio>
#include <cstring>
#include "../src/Library/Utilities/RoughDielectricEnergy.h"
#include <iostream>
#include <random>
#include <cmath>
#include "../src/Library/Utilities/MicrofacetUtils.h"
#include <array>
#include <limits>
#include "../src/Library/RISE_API.h"
#include "../src/Library/Job.h"
#include "../src/Library/Interfaces/IJobPriv.h"
#include "../src/Library/Interfaces/IScenePriv.h"
#include "../src/Library/Materials/RoughDielectricMaterial.h"
#include "../src/Library/Painters/UniformScalarPainter.h"
#include "../src/Library/Painters/RGBScalarPainter.h"
#include "../src/Library/Objects/SnapshotLeafClone.h"
#include "../src/Library/SceneEditor/MaterialIntrospection.h"
#include "../src/Library/Utilities/ISampler.h"
#include "../src/Library/Utilities/IORStackSeeding.h"
#include "../src/Library/Rendering/RayCaster.h"
#include "../src/Library/Shaders/PathTracingIntegrator.h"
#include "../src/Library/Shaders/BDPTIntegrator.h"
#include "../src/Library/Materials/CompositeMaterial.h"
#include "../src/Library/Materials/DielectricMaterial.h"
#include "../src/Library/Rendering/PathTracingSpectralRasterizer.h"
#include "../src/Library/Managers/ObjectManager.h"
#include "TestTempDir.h"
#include <fstream>

// ============================================================================
//  Sub-suite: RoughDielectricEnergyTest (from RoughDielectricEnergyTest.cpp)
// ============================================================================
namespace Suite_RoughDielectricEnergyTest {
// Two-sided compensated-furnace, adjoint, sampler/PDF and collapse oracles.
using namespace RISE;
namespace RD=MicrofacetUtils::RoughDielectric;
namespace MS=RoughDielectricEnergy;
static int passed=0,failed=0;
static void Check(bool ok,const char* name) { if(ok) ++passed; else { ++failed; if(failed<20) std::cout<<"FAIL: "<<name<<'\n'; } }
static bool Close(Scalar a,Scalar b,Scalar e=1e-9) { return std::isfinite(a) && std::isfinite(b) && std::abs(a-b)<=e*std::max(Scalar(1),std::max(std::abs(a),std::abs(b))); }
static Vector3 Unit(Scalar x,Scalar y,Scalar z) { return RD::NormalizeScaled(Vector3(x,y,z),Vector3(1,1,1)); }
static Vector3 Other(const Vector3& w) { return Vector3(-w.x,w.y,-w.z); }
static std::mt19937_64 rng(123456);
static Scalar Random() { return std::generate_canonical<Scalar,53>(rng); }

static void Furnace() {
    Scalar maxError=0;
    for(Scalar ax : {.03,.2,.7,1.}) for(Scalar ratio : {.04,.4,1.})
    for(Scalar mu : {.05,.3,1.}) for(Scalar eta : {1./3,2./3,1.25,1.5,3.}) {
        const Vector3 wi(std::sqrt((1-mu)*(1+mu))*.8,std::sqrt((1-mu)*(1+mu))*.6,mu);
        MS::Model model(wi,ax,ax*ratio,eta);
        Scalar single=0;
        constexpr int n=16384;
        for(int i=0;i<n;++i) {
            const auto draw=RD::Draw(wi,ax,ax*ratio,eta,Random(),Random(),Random(),false);
            if(draw.valid) single+=draw.weight;
        }
        const Scalar total=single/n+model.MissingEnergy();
        maxError=std::max(maxError,std::abs(total-1));
        if(std::abs(total-1)>.035) std::cout<<"furnace ax="<<ax<<" ratio="<<ratio<<" mu="<<mu<<" eta="<<eta<<" energy="<<total<<'\n';
        Check(std::abs(total-1)<.035,"combined R+T furnace against independent SS trials");
    }
    std::cout<<"maximum furnace error "<<maxError<<'\n';
    for(Scalar eta : {1-1e-8,1+1e-8,1.01,1/1.01,100.,.01}) for(Scalar mu : {1e-8,.001,.05}) {
        const Vector3 wi(std::sqrt((1-mu)*(1+mu)),0,mu);
        MS::Model model(wi,.7,.7,eta);
        Scalar sum=0;
        for(int i=0;i<65536;++i) {
            const auto s=RD::Draw(wi,.7,.7,eta,Random(),Random(),Random(),false);
            if(s.valid) sum+=s.weight;
        }
        const Scalar energy=sum/65536+model.MissingEnergy();
        if(std::abs(energy-1)>.05) std::cout<<"boundary eta "<<eta<<" mu "<<mu<<" energy "<<energy<<'\n';
        Check(std::abs(energy-1)<.05,"near-matched/grazing and high-contrast furnace calibration");
    }
    for(Scalar eta : {std::nextafter(Scalar(1),Scalar(0)),std::nextafter(Scalar(1),Scalar(2))}) {
        const Vector3 wi(0,std::sqrt(1-1e-18),1e-9);
        MS::Model model(wi,.7,1e-20,eta);
        Scalar sum=0;
        for(int i=0;i<65536;++i) {
            const auto s=RD::Draw(wi,.7,1e-20,eta,Random(),Random(),Random(),false);
            if(s.valid) sum+=s.weight;
        }
        const Scalar energy=sum/65536+model.MissingEnergy();
        if(std::abs(energy-1)>.05) std::cout<<"adjacent narrow-axis furnace energy "<<energy<<'\n';
        Check(std::abs(energy-1)<.05,"machine-adjacent index retains narrow-axis grazing Fresnel/TIR");
    }
}
static void Identities() {
    const Vector3 wi=Unit(.7,.2,1);
    for(Scalar eta : {1./3,2./3,1.25,1.5,3.}) {
        MS::Model m(wi,.2,.7,eta);
        for(int i=0;i<400;++i) {
            const Vector3 wo=Unit(2*Random()-1,2*Random()-1,2*Random()-1);
            const auto f=m.Evaluate(wo,true);
            const Vector3 reverseWi=wo.z>0 ? wo : Other(wo);
            const Vector3 reverseWo=wo.z>0 ? wi : Other(wi);
            const auto reverse=MS::Model(reverseWi,.2,.7,wo.z>0 ? eta : 1/eta).Evaluate(reverseWo,false);
            Check(Close(f.f,reverse.f),"adjoint reciprocity, including opposite-side tail");
            const auto axes=MS::Model(Vector3(wi.y,wi.x,wi.z),.7,.2,eta).Evaluate(Vector3(wo.y,wo.x,wo.z),true);
            Check(Close(f.f,axes.f) && Close(f.pdf,axes.pdf),"axis exchange symmetry");
            const auto raw=RD::Evaluate(wi,wo,.2,.7,eta,true);
            Check(f.f>=raw.f,"compensation adds nonnegative energy");
        }
    }
    for(Scalar u : {Scalar(0),Scalar(.5),std::nextafter(Scalar(1),Scalar(0))}) {
        const auto equal=MS::Model(wi,.2,.7,1).Draw(u,u,u,u,true);
        Check(equal.valid && equal.delta && equal.transmission && equal.weight==1,"equal-index delta remains exact");
        const auto smooth=MS::Model(wi,0,0,1.5).Draw(u,u,u,u,false);
        Check(smooth.valid && smooth.delta,"smooth delta has no compensation");
        const auto tail=MS::Model(wi,.4,.7,1.5).Draw(u,u,.5,0,false);
        Check(tail.valid && !tail.delta && tail.pdf>0 && std::isfinite(tail.weight),"tail inverse CDF endpoints are valid");
    }
}
static void Sampler() {
    const Vector3 wi=Unit(.6,.2,1);
    for(Scalar eta : {2./3,1.5}) {
        MS::Model m(wi,.4,.7,eta);
        Scalar integralPdf=0,integralEnergy=0;
        constexpr int nMu=512,nPhi=256,n=100000;
        for(int side : {-1,1}) for(int c=0;c<nMu;++c) for(int p=0;p<nPhi;++p) {
            const Scalar mu=(c+.5)/nMu,phi=TWO_PI*(p+.5)/nPhi,r=std::sqrt(1-mu*mu);
            const Vector3 wo(r*std::cos(phi),r*std::sin(phi),side*mu);
            const auto f=m.Evaluate(wo,false);
            integralPdf+=f.pdf*TWO_PI/(nMu*nPhi);
            integralEnergy+=f.f*mu*TWO_PI/(nMu*nPhi);
        }
        Scalar weight=0,accepted=0;
        for(int k=0;k<n;++k) {
            const auto s=m.Draw(Random(),Random(),Random(),Random(),false);
            if(!s.valid) continue;
            ++accepted; weight+=s.weight;
            const auto e=m.Evaluate(s.wo,false);
            Check(Close(s.pdf,e.pdf) && Close(s.f,e.f),"sample/evaluation aggregate density and value");
            Check(Close(s.weight,s.f*std::abs(s.wo.z)/s.pdf),"sample f*cos/pdf includes the tail exactly once");
        }
        std::cout<<"eta "<<eta<<" accepted "<<accepted/n<<" pdf "<<integralPdf<<" sampled energy "<<weight/n<<" integrated "<<integralEnergy<<'\n';
        Check(std::abs(accepted/n-integralPdf)<.008,"accepted sample mass vs independent spherical quadrature");
        Check(std::abs(weight/n-integralEnergy)<.012,"sampled energy vs independent spherical quadrature");
        Check(std::abs(weight/n-1)<.025,"compensated sampling furnace");
    }
}
static void ScaledLimits() {
    for(Scalar alpha : {0.,.4,1e-200}) for(Scalar eta : {2./3,1.,1.5,1e-150})
    for(Scalar technique : {0.,.99}) for(Scalar lobe : {0.,.25}) for(bool radiance : {false,true}) {
        const auto draw=MS::Model(Unit(.6,.2,1),alpha,alpha,eta).Draw(.25,.25,lobe,technique,radiance);
        if(!draw.valid) continue;
        Check(draw.f==std::scalbn(draw.fMantissa,draw.fExponent),"sample scaled value represents its aggregate BSDF");
        Check(draw.pdf==std::scalbn(draw.pdfMantissa,draw.pdfExponent),"sample scaled density represents its aggregate PDF");
    }
    for(Scalar alpha : {1e-200,1e-100,.2}) for(Scalar eta : {1e-150,1.5,1e150}) {
        const auto draw=MS::Model(Vector3(0,0,1),alpha,alpha,eta).Draw(.25,.25,0,.9,true);
        Check(draw.valid && std::isfinite(draw.weight),"scaled mixture retains representable radiance throughput");
        Check(!std::isnan(draw.f) && !std::isnan(draw.pdf),"scaled mixture density/value do not form inf/inf");
    }
    const auto invalid=MS::Model(Vector3(0,0,1),.2,.2,0).Evaluate(Vector3(0,0,-1),true);
    Check(invalid.f==0 && invalid.pdf==0,"invalid indices remain a null evaluator");
    for(Scalar alpha : {1e-300,1e-200,1e-100}) {
        const auto draw=MS::Model(Unit(10,0,1),alpha,alpha,1.5).Draw(0,0,.5,0,false);
        Check(draw.valid && std::isfinite(draw.weight),"tiny-profile CDF retains a finite valid sample");
    }
}
int Run() {
    Identities(); Furnace(); Sampler(); ScaledLimits();
    std::cout<<passed<<" passed, "<<failed<<" failed\n";
    return failed ? 1 : 0;
}

} // namespace Suite_RoughDielectricEnergyTest

// ============================================================================
//  Sub-suite: RoughDielectricKernelTest (from RoughDielectricKernelTest.cpp)
// ============================================================================
namespace Suite_RoughDielectricKernelTest {
// Tier 1.1: exact limits, adjoint reciprocity, independent Walter evaluation,
// a numerical refraction Jacobian, and sampled-vs-integrated probability law.
// The kernel is single scattering; a furnace may lose energy to null events.


using namespace RISE;
namespace RD = MicrofacetUtils::RoughDielectric;

static int passed = 0, failed = 0;
static void Check( bool ok, const char* label )
{
	if( ok ) ++passed;
	else { ++failed; if( failed <= 12 ) std::cout << "FAIL: " << label << '\n'; }
}

static bool Close( double a, double b, double relative = 1e-10 )
{
	return std::isfinite( a ) && std::isfinite( b ) &&
		std::abs( a - b ) <= relative * std::max( 1.0, std::max( std::abs( a ), std::abs( b ) ) );
}

static Vector3 Unit( double x, double y, double z )
{
	return Vector3Ops::Normalize( Vector3( x, y, z ) );
}

// Independent direct Walter equations. Deliberately uses Lambda and the
// unreduced Jacobian instead of the kernel's projected-length formulation.
static RD::Evaluation Reference( const Vector3& wi, const Vector3& wo,
	double ax, double ay, double eta, bool radiance )
{
	RD::Evaluation result;
	const bool reflection = wo.z > 0;
	Vector3 m = Vector3Ops::Normalize( wi + wo * ( reflection ? 1.0 : eta ) );
	if( m.z < 0 ) m = -m;
	const double ci = Vector3Ops::Dot( wi, m ), co = Vector3Ops::Dot( wo, m );
	if( ci <= 0 || ( reflection ? co <= 0 : co >= 0 ) ) return result;
	const double sinT = std::sqrt( std::max( 0.0, 1 - ci * ci ) ) / eta;
	double F = 1;
	if( sinT < 1 ) {
		const double ct = std::sqrt( 1 - sinT * sinT );
		const double rs = ( ci - eta * ct ) / ( ci + eta * ct );
		const double rp = ( eta * ci - ct ) / ( eta * ci + ct );
		F = ( rs * rs + rp * rp ) / 2;
	}
	const double q = m.x * m.x / ( ax * ax ) + m.y * m.y / ( ay * ay ) + m.z * m.z;
	const double D = 1 / ( PI * ax * ay * q * q );
	const auto lambda = [ax,ay]( const Vector3& w ) {
		return ( std::sqrt( 1 + ( ax*ax*w.x*w.x + ay*ay*w.y*w.y ) / ( w.z*w.z ) ) - 1 ) / 2;
	};
	const double G1 = 1 / ( 1 + lambda( wi ) );
	const double G2 = 1 / ( 1 + lambda( wi ) + lambda( wo ) );
	const double pm = D * G1 * ci / wi.z;
	if( reflection ) {
		result.f = F * D * G2 / ( 4 * wi.z * wo.z );
		result.pdf = F * pm / ( 4 * ci );
	} else {
		const double denom = co + ci / eta;
		result.f = ( 1 - F ) * D * G2 * std::abs( ci * co / ( wi.z * wo.z * denom * denom ) );
		result.pdf = ( 1 - F ) * pm * std::abs( co ) / ( denom * denom );
		if( radiance ) result.f /= eta * eta;
	}
	return result;
}

static void ExactLimits()
{
	const Vector3 wi( 0, 0, 1 );
	const double D = 1 / ( PI * 0.2 * 0.4 );
	const auto r = RD::Evaluate( wi, wi, 0.2, 0.4, 1.5, false );
	Check( Close( r.f, 0.04 * D / 4 ) && Close( r.pdf, r.f ), "normal reflection: Fresnel, NDF, G2, and Jacobian" );
	const auto t = RD::Evaluate( wi, -wi, 0.2, 0.4, 1.5, false );
	const auto tr = RD::Evaluate( wi, -wi, 0.2, 0.4, 1.5, true );
	Check( Close( t.f, 0.96 * D * 9 ) && Close( t.pdf, t.f ), "normal transmission: squared refractive Jacobian" );
	Check( Close( tr.f, t.f / 2.25 ) && tr.pdf == t.pdf, "radiance scaling changes the value, not the PDF" );
	for( const auto& widths : { std::array<double,2>{0,0}, {0.3,0.7} } ) {
		const Vector3 incident = Unit( 0.7, 0.2, 1 );
		const auto equal = RD::Draw( incident, widths[0], widths[1], 1, 0.4, 0.6, 0, true );
		Check( equal.valid && equal.delta && equal.transmission && equal.pdf == 1 && equal.weight == 1 &&
			Vector3Ops::SquaredModulus( equal.wo + incident ) == 0, "equal indices collapse to exact straight-through delta" );
		Check( RD::Evaluate( incident, -incident, widths[0], widths[1], 1, false ).pdf == 0,
			"delta has no solid-angle density" );
	}
	const auto sr = RD::Draw( wi, 0, 0, 1.5, 0.2, 0.3, 0, true );
	const auto st = RD::Draw( wi, 0, 0, 1.5, 0.2, 0.3, 0.5, true );
	Check( sr.valid && sr.delta && !sr.transmission && Close( sr.pdf, 0.04 ) && sr.weight == 1,
		"smooth reflection has Fresnel probability mass and unit weight" );
	Check( st.valid && st.delta && st.transmission && Close( st.pdf, 0.96 ) && Close( st.weight, 1/2.25 ),
		"smooth transmission has radiance weight, without a second Fresnel factor" );
	const auto tir = RD::Draw( Unit( std::sqrt(3.0), 0, 1 ), 0, 0, 2.0/3, 0.2, 0.3, 0.99, true );
	Check( tir.valid && !tir.transmission && tir.pdf == 1 && tir.weight == 1, "smooth inside incidence above the critical angle is TIR" );
	Check( !RD::Draw( wi, 0, 0.2, 1.5, 0.1, 0.2, 0.3, false ).valid, "one zero roughness axis is explicitly unsupported" );
	Check( !RD::Draw( wi, 0.2, 0.2, 0, 0.1, 0.2, 0.3, false ).valid &&
		!RD::Draw( wi, 0.2, 0.2, 1.5, 0.1, 1, 0.3, false ).valid, "invalid index and closed-right random input are rejected" );
	for( double eta : { 1e-200, 1e200 } ) {
		const auto extreme = RD::Draw( wi, 0, 0, eta, 0.2, 0.3, 0.5, false );
		Check( extreme.valid && !extreme.transmission && extreme.pdf == 1 && extreme.weight == 1,
			"extreme finite index: normal-incidence Fresnel limit is unit reflection, without squaring eta" );
		const auto importance=RD::Evaluate(wi,-wi,0.2,0.4,eta,false);
		const auto radiance=RD::Evaluate(wi,-wi,0.2,0.4,eta,true);
		const double tail=4*std::min(eta,1/eta)*D;
		Check(importance.positiveDensity && radiance.positiveDensity &&
			(eta<1 ? radiance.f>0 && Close(radiance.f/tail,1,1e-12) && importance.pdf==0 :
			importance.pdf>0 && Close(importance.pdf/tail,1,1e-12) && radiance.f==0),
			"extreme-index Fresnel transmission tail survives rounded reflection and density conversion" );
		const auto rare=RD::Draw(wi,0,0,eta,0.2,0.3,0,false);
		Check(rare.valid && rare.transmission && rare.pdf>0 && Close(rare.pdf/(4*std::min(eta,1/eta)),1,1e-12),
			"smaller-lobe-first selection retains a representable tiny Fresnel transmission mass" );
		const auto rareRough=RD::Draw(wi,0.2,0.4,eta,0.2,0,0,false);
		Check(rareRough.valid && rareRough.transmission && rareRough.weight==1,
			"a positive sampled density converting to zero does not discard its finite throughput" );
		if(eta<1) {
			const auto rareRadiance=RD::Draw(wi,0,0,eta,0.2,0.3,0,true);
			Check(rareRadiance.valid && std::isfinite(rareRadiance.f) && Close(rareRadiance.f/(4/eta),1,1e-12),
				"delta value remains finite when its separate radiance weight exceeds Scalar range" );
		}
	}
	Check( !RD::ValidParameters(1e155,1e155,1.5) &&
		!RD::Draw(Unit(0.3,0.2,1),1e155,1e155,1.5,0.2,0.4,0.5,false).valid,
		"widths above one are explicitly outside this kernel's supported roughness domain" );
}

static void AdjacentIndicesAndEndpoints()
{
	for( double eta : { std::nextafter(1.0,0.0), std::nextafter(1.0,2.0), 1-1e-12, 1+1e-12 } ) {
		const double delta=eta-1;
		const double F=(delta/(eta+1))*(delta/(eta+1));
		const double expected=(1-F)/(PI*0.2*0.4)*(eta/delta)*(eta/delta);
		const auto directional=RD::Evaluate(Vector3(0,0,1),Vector3(0,0,-1),0.2,0.4,eta,false);
		const auto sampled=RD::Draw(Vector3(0,0,1),0.2,0.4,eta,0.2,0,0.5,false);
		Check( Close(directional.pdf,expected,1e-12) && Close(directional.f,expected,1e-12),
			"adjacent-index normal-incidence directional value and PDF match analytic Jacobian, separately" );
		Check( sampled.valid && Close(sampled.pdf,expected,1e-12) && Close(sampled.f,expected,1e-12) &&
			sampled.wo.z == -1, "adjacent-index normal-incidence draw preserves exact contrast and direction" );
	}
	const Vector3 wi = Unit(0.3,0.2,1);
	const double ax=0.3, ay=0.6;
	const double lambda=(std::sqrt(1+(ax*ax*wi.x*wi.x+ay*ay*wi.y*wi.y)/(wi.z*wi.z))-1)/2;
	const double expectedWeight=(1+lambda)/(1+2*lambda);
	for( double eta : { std::nextafter(1.0,0.0), std::nextafter(1.0,2.0) } ) {
		// This exact draw formerly lost m.z when m was reconstructed from wo.
		const auto regression=RD::Draw(wi,ax,ay,eta,0.5066881612090306,0.99892030650086816,0.5,false);
		Check(regression.valid && regression.transmission && std::isfinite(regression.pdf),
			"adjacent-index regression retains the sampled normal instead of creating a null event");
		std::mt19937_64 rng(217507);
		const auto uniform=[&rng](){return std::generate_canonical<double,53>(rng);};
		double totalWeight=0;
		for(int n=0;n<10000;++n) {
			const double u=uniform(),v=uniform();
			const auto s=RD::Draw(wi,ax,ay,eta,u,v,0.5,false);
			Check(s.valid && s.transmission && !s.delta && std::isfinite(s.pdf) &&
				std::isfinite(s.f) && Close(s.weight,expectedWeight,1e-12),
				"adjacent-index VNDF transmission has no artificial rejection or energy loss");
			totalWeight+=s.valid?s.weight:0;
		}
		Check(Close(totalWeight/10000,expectedWeight,1e-12),
			"adjacent-index mean equals the analytic single-scatter G2/G1 limit");
	}
	const double upper=std::nextafter(1.0,0.0);
	for(double u : {0.0,upper}) {
		const auto lowerRadial=RD::Draw(Vector3(0,0,1),0.1,0.1,1.5,u,0,0.5,false);
		Check(lowerRadial.valid && lowerRadial.transmission,
			"normal incidence accepts lower radial endpoint at both azimuth endpoints");
		const auto upperRadial=RD::Draw(Unit(1,0,1e-10),0.1,0.1,1.5,u,upper,0,false);
		Check(upperRadial.valid && upperRadial.transmission,
			"grazing incidence accepts known valid upper radial and azimuth endpoint transmissions");
	}
}

static void EvaluationAndAdjoint()
{
	std::mt19937_64 rng( 217507 );
	const auto uniform = [&rng]() { return std::generate_canonical<double,53>( rng ); };
	for( const double eta : { 1.5, 2.0/3, 1.01, 0.99 } ) {
		int accepted = 0;
		for( int n = 0; n < 3000; ++n ) {
			const Vector3 wi = Unit( 2 * uniform() - 1, 2 * uniform() - 1, 0.02 + uniform() );
			const double u = uniform(), v = uniform(), lobe = uniform();
			const auto s = RD::Draw( wi, 0.25, 0.7, eta, u, v, lobe, false );
			if( !s.valid ) continue;
			++accepted;
			const auto ref = Reference( wi, s.wo, 0.25, 0.7, eta, false );
			const auto directional = RD::Evaluate( wi, s.wo, 0.25, 0.7, eta, false );
			Check( Close( s.f, ref.f, 2e-8 ) && Close( s.pdf, ref.pdf, 2e-8 ), "evaluation agrees with independent unreduced Walter equations" );
			Check( Close( directional.f, ref.f, 2e-8 ) && Close( directional.pdf, ref.pdf, 2e-8 ),
				"direction-only evaluation agrees with independent Walter value and PDF" );
			Check( Close( s.f * std::abs(s.wo.z) / s.pdf, s.weight, 2e-8 ), "sample throughput agrees with f*cos/pdf" );
			Check( s.weight >= 0 && s.weight <= 1 + 1e-12, "single-scatter importance weight cannot create energy" );
			if( s.transmission ) {
				// Rotate both directions by pi about x to face the other medium.
				const Vector3 backWi( s.wo.x, -s.wo.y, -s.wo.z ), backWo( wi.x, -wi.y, -wi.z );
				const auto forward = RD::Evaluate( wi, s.wo, 0.25, 0.7, eta, true );
				const auto backward = RD::Evaluate( backWi, backWo, 0.25, 0.7, 1/eta, false );
				Check( Close( forward.f, backward.f, 2e-8 ), "radiance/importance adjoint reciprocity across the interface" );
			} else {
				const auto backward = RD::Evaluate( s.wo, wi, 0.25, 0.7, eta, false );
				Check( Close( s.f, backward.f, 2e-8 ), "reflection reciprocity" );
			}
		}
		Check( accepted > 0, "every tested index ratio actually exercises non-null rough scattering" );
	}
	for( const double eta : { 1-1e-7, 1+1e-7 } ) {
		const auto s = RD::Draw( Unit(0.3,0.2,1), 0.3, 0.6, eta, 0.2, 0.4, 0.5, true );
		Check( s.valid && s.transmission && std::isfinite(s.f) && std::isfinite(s.pdf) &&
			Close( s.f * std::abs(s.wo.z) / s.pdf, s.weight, 1e-6 ), "near-unity index: rationalized denominator remains finite and consistent" );
	}
}

static void RefractionJacobian()
{
	const Vector3 wi = Unit( 0.3, 0.2, 1 );
	const double theta = 2.7, phi = 0.7, h = 1e-5;
	for( const double eta : { 1.5, 2.0/3 } ) {
		const auto direction = []( double t, double p ) { return Vector3( std::sin(t)*std::cos(p), std::sin(t)*std::sin(p), std::cos(t) ); };
		const auto half = [&]( double t, double p ) {
			Vector3 m = Vector3Ops::Normalize( wi + direction(t,p) * eta );
			return m.z < 0 ? -m : m;
		};
		const Vector3 dt = ( half(theta+h,phi) - half(theta-h,phi) ) * (1/(2*h));
		const Vector3 dp = ( half(theta,phi+h) - half(theta,phi-h) ) * (1/(2*h));
		const double numerical = std::sqrt( Vector3Ops::SquaredModulus( Vector3Ops::Cross(dt,dp) ) ) / std::sin(theta);
		const Vector3 wo = direction(theta,phi), m = half(theta,phi);
		const double denom = Vector3Ops::Dot(wo,m) + Vector3Ops::Dot(wi,m)/eta;
		const double analytic = std::abs(Vector3Ops::Dot(wo,m)) / (denom*denom);
		Check( Close( numerical, analytic, 1e-8 ), "transmission Jacobian agrees with an independent spherical finite difference" );
	}
}

static void BoundaryCases()
{
	int accepted = 0;
	for( double ax : { 1e-6, 0.001, 0.1, 1.0 } )
	for( double ay : { 1e-6, 0.001, 0.1, 1.0 } )
	for( double eta : { 2.0/3, 1.0, 1+1e-12, 1.5 } )
	for( double z : { 1e-10, 0.01, 0.5, 1.0 } )
	for( double u : { 0.0, 0.5, std::nextafter(1.0,0.0) } )
	for( double v : { 0.0, 0.5, std::nextafter(1.0,0.0) } )
	for( double lobe : { 0.0, 0.5, std::nextafter(1.0,0.0) } ) {
		const auto s = RD::Draw( Unit(std::sqrt(1-z*z),0,z), ax, ay, eta, u, v, lobe, true );
		if( !s.valid ) continue;
		++accepted;
		Check( std::isfinite(s.f) && std::isfinite(s.pdf) && std::isfinite(s.weight) &&
			s.weight >= 0 && Close(Vector3Ops::SquaredModulus(s.wo),1,1e-10),
			"grazing, anisotropic, low-contrast-index, and random endpoint samples stay finite and unit length" );
	}
	Check( accepted > 0, "boundary sweep actually exercises accepted samples" );
}

static void ExtremeScaleArithmetic()
{
	// Here the NDF itself and the final f/PDF are representable, while
	// the unreduced product of two inverse widths overflows.
	const auto offPeak=RD::Evaluate(Vector3(0,0,1),Vector3(2e-200,0,1),1e-300,1e-300,1.5,false);
	const double expectedOffPeak=1e198*INV_PI;
	Check(Close(offPeak.f,expectedOffPeak,1e-12) && Close(offPeak.pdf,expectedOffPeak,1e-12),
		"tiny-width off-peak evaluation keeps cancelling NDF factors scaled until the final value");
	const double alpha=1e-160, radial=1-1e-8;
	const double slopeScale=(1-radial)/alpha;
	const double expectedDraw=0.01*INV_PI*slopeScale*slopeScale;
	const auto narrow=RD::Draw(Vector3(0,0,1),alpha,alpha,1.5,0.5,radial,0,false);
	Check(narrow.valid && Close(narrow.f,expectedDraw,1e-12) && Close(narrow.pdf,expectedDraw,1e-12),
		"tiny-width draw has independently predicted finite value and density");

	// Normalize the stretched incident vector analytically before applying
	// the projected-disk warp and GGX stretch. Reference algebra is order one;
	// only the final direction's z component is multiplied by the tiny width.
	// Independent ordinary projected-disk equations at Vh=(1,0,1)/sqrt(2).
	const double vh=1/std::sqrt(2.0), diskX=std::sqrt(0.4)*std::cos(TWO_PI*0.2);
	const double diskY=std::sqrt(0.4)*std::sin(TWO_PI*0.2), blend=(1+vh)/2;
	const double warpedY=(1-blend)*std::sqrt(1-diskX*diskX)+blend*diskY;
	const double alignedZ=std::sqrt(1-diskX*diskX-warpedY*warpedY);
	const double cx=vh*(alignedZ-warpedY), cy=diskX, cz=vh*(alignedZ+warpedY);
	const double ratio=1+2*cx/cz;
	const double expectedWeight=ratio*(1+std::sqrt(2.0))/(ratio*std::sqrt(2.0)+std::sqrt(1+ratio*ratio));
	for(double width : {1e-160,1e-170,1e-200,1e-300}) {
		const auto grazing=RD::Draw(Vector3(1,0,width),width,width,1.5,0.2,0.4,0.5,false);
		Check(grazing.valid && !grazing.transmission && std::isfinite(grazing.weight) &&
			Close(grazing.wo.z/width,ratio,1e-12) && Close(grazing.weight,expectedWeight,1e-12),
			"subnormal-squared stretches preserve the sampled direction and finite analytic G2/G1 throughput");
	}
	for(double width : {std::numeric_limits<double>::denorm_min(),1e-320,1e-310}) {
		const auto s=RD::Draw(Vector3(1,0,width),width,width,1.5,0.2,0.4,0.5,false);
		const double zRatio=s.wo.z/width;
		const double reference=zRatio*(1+std::sqrt(2.0))/(zRatio*std::sqrt(2.0)+std::sqrt(1+zRatio*zRatio));
		Check(s.valid && std::isfinite(s.weight) && Close(s.weight,reference,1e-12),
			"subnormal projected lengths retain dimensionless masking ratios for the returned direction");
		if(width==std::numeric_limits<double>::denorm_min()) {
			const auto normalized=RD::NormalizeScaled(Vector3(0.75,0,1),Vector3(width,1,1));
			Check(normalized.x==width,"normalization rounds a subnormal component once, after dividing by its length");
		}
	}

	const double eta=1e160, width=1e-160;
	const double expectedRadiance=(1/eta)/eta;
	const auto smooth=RD::Draw(Vector3(1,0,width),0,0,eta,0.2,0.4,0.9,true);
	Check(smooth.valid && smooth.transmission && smooth.weight>0 && smooth.weight==expectedRadiance &&
		smooth.f==0.5*expectedRadiance && smooth.wo.x/width==-1 && smooth.wo.z==-1,
		"extreme-index smooth Snell direction and representable radiance throughput survive eta-squared overflow");
	const auto rough=RD::Draw(Vector3(1,0,width),width,width,eta,0.2,0.4,0,true);
	const double a=1+cx/cz;
	const double q=1+(cx/cz)*(cx/cz)+(cy/cz)*(cy/cz);
	const double rp=(a-1)/(a+1), F=0.5*(1+rp*rp);
	const double referenceRadiance=2*(1-F)*a/(PI*q*q*(1+std::sqrt(2.0)));
	Check(rough.valid && rough.transmission && rough.weight>0 && rough.weight==expectedRadiance &&
		Close(rough.f,referenceRadiance,1e-12) && Close(rough.wo.x/width,-a,1e-12) && Close(rough.wo.y/width,-cy/cz,1e-12),
		"extreme-index rough direction, radiance BSDF, and finite throughput match scaled analytic refraction");
	const auto directional=RD::Evaluate(Vector3(1,0,width),rough.wo,width,width,eta,true);
	Check(Close(directional.f,referenceRadiance,1e-12),
		"extreme-index direction-only BSDF agrees with the independent scaled radiance reference");
}

static void GrazingAdjacentIndicesAndDiskEndpoints()
{
	for(double eta : {std::nextafter(1.0,0.0),std::nextafter(1.0,2.0),1-1e-12,1+1e-12})
	for(double z : {1e-8,1.6e-8,1e-7,2e-6}) {
		const Vector3 wi(std::sqrt((1-z)*(1+z)),0,z);
		const double delta=(eta-1)*(eta+1)+z*z;
		for(double width : {0.0,1e-30}) {
			if(delta<=0) {
				const auto s=RD::Draw(wi,width,width,eta,0.2,0,0.5,false);
				Check(s.valid && !s.transmission,"grazing adjacent-index critical crossing is TIR only on the analytic side");
			} else {
				const double ct=std::sqrt(delta)/eta;
				const double rs=(z-eta*ct)/(z+eta*ct),rp=(eta*z-ct)/(eta*z+ct);
				const double F=(rs*rs+rp*rp)/2, T=1-F;
				const double u=T<F?T/2:(1+F)/2;
				const auto s=RD::Draw(wi,width,width,eta,0.2,0,u,false);
				Check(s.valid && s.transmission && Close(s.wo.z/(-ct),1,1e-12) &&
					Close(s.wo.x,-wi.x/eta,1e-12) && Close(Vector3Ops::SquaredModulus(s.wo),1,1e-12),
					"grazing adjacent-index Snell direction retains the small incident cosine");
				if(width==0) Check(Close(s.pdf/T,1,1e-12),"grazing adjacent-index Fresnel mass matches independent analytic contrast");
			}
		}
	}
	const double v=std::nextafter(1.0,0.0), phi=PI, r=std::sqrt(v);
	const double q=std::sqrt((1-v)+v*std::sin(phi)*std::sin(phi)),d=r*std::sin(phi);
	// Vh=(1,0,0), T1=(0,1,0), T2=(0,0,1). Independent
	// projected-disk reference, with the small q-d difference factored.
	const double y=(q+d)/2, x=std::sqrt((0.5*(1-v)/(q+d))*(q+y));
	const Vector3 normal=Unit(x,r*std::cos(phi),y);
	const double ct=std::sqrt(1-(1-normal.x*normal.x)/2.25);
	const Vector3 expected=Vector3(-1/1.5,0,0)+normal*(normal.x/1.5-ct);
	const auto anti=RD::Draw(Vector3(1,0,1e-300),1,1,1.5,0.5,v,0,false);
	Check(anti.valid && anti.transmission && Close(anti.wo.x,expected.x,1e-12) &&
		Close(anti.wo.y,expected.y,1e-12) && Close(anti.wo.z/expected.z,1,1e-12),
		"anti-aligned grazing VNDF endpoint matches independent projected-disk direction");
	const auto horizon=RD::Draw(Vector3(1,0,1e-300),1,1,1.5,0.75,v,0,false);
	Check(horizon.valid && !horizon.transmission && horizon.wo.z>0 && Close(horizon.wo.z/(1-v),0.5,1e-10),
		"grazing disk warp preserves its tiny positive horizon height");
	const auto tilted=RD::Draw(Unit(std::sqrt(0.75),0,0.5),1,1,1.5,0.75,v,0.5,false);
	Check(tilted.valid && tilted.transmission && tilted.pdf>0,"tilted-view disk boundary retains a positive sampled density");
	for(double z : {0.1,0.2,0.3,0.4,0.5,0.6,0.7,0.8,0.9}) {
		const Vector3 wi=Unit(std::sqrt((1-z)*(1+z)),0,z);
		const auto first=RD::Draw(wi,1,1,1.5,0.75,v,0,false);
		const auto second=RD::Draw(wi,1,1,1.5,0.75,v,0.5,false);
		Check((first.valid && first.transmission && first.pdf>0) || (second.valid && second.transmission && second.pdf>0),
			"positive disk-boundary transmission survives across view tilts");
	}
}

static void ScaledMaskingAndTinyDiskComponents()
{
	const double c=std::sqrt(0.5),ct=std::sqrt(1-0.5/2.25);
	const double rs=(c-1.5*ct)/(c+1.5*ct),rp=(1.5*c-ct)/(1.5*c+ct);
	const double F=(rs*rs+rp*rp)/2;
	for(double alpha : {0.25,0.3,0.75,1.0}) {
		const double denom=0.5*(alpha*alpha-1)+1;
		const double D=alpha*alpha/(PI*denom*denom), expected=F*D/(2*alpha);
		for(double z : {std::numeric_limits<double>::denorm_min(),1e-320,1e-310,1e-300}) {
			const auto e=RD::Evaluate(Vector3(1,0,z),Vector3(0,0,1),alpha,alpha,1.5,false);
			Check(e.positiveDensity && Close(e.f/expected,1,1e-12) && Close(e.pdf/expected,1,1e-12) && e.weight==1,
				"ordinary-width subnormal grazing BSDF and PDF match the analytic finite limit");
			const auto paired=RD::Evaluate(Vector3(1,0,z),Vector3(1,0,3*z),alpha,alpha,1.5,false);
			Check(paired.positiveDensity && Close(paired.weight,0.75,1e-12),
				"two subnormal masking fractions retain their analytic throughput ratio");
		}
	}
	for(double radial : {std::numeric_limits<double>::denorm_min(),1e-300,1e-30,0.25})
	for(double azimuth : {0.25,0.75}) {
		const auto s=RD::Draw(Vector3(0,0,1),1,1,1.5,azimuth,radial,0,false);
		const double expected=(azimuth==0.25?2:-2)*std::sqrt(radial)*std::sqrt(1-radial);
		Check(s.valid && !s.transmission && s.wo.y!=0 && Close(s.wo.y/expected,1,1e-12),
			"normal-view disk warp preserves representable tiny signed components");
	}
}

static void LowIndexNearNormal()
{
	const Vector3 wi=Unit(1e-9,0,1);
	for(double width : {0.0,1e-12}) {
		const auto tir=RD::Draw(wi,width,width,1e-10,0.2,0,0,false);
		Check(tir.valid && !tir.transmission && Close(Vector3Ops::SquaredModulus(tir.wo),1,1e-12),
			"near-normal low-index TIR survives an incident cosine rounded to one");
		const auto transmitted=RD::Draw(wi,width,width,1e-8,0.2,0,0,false);
		Check(transmitted.valid && transmitted.transmission && Close(transmitted.wo.x,-0.1,1e-12) &&
			Close(transmitted.wo.z,-std::sqrt(0.99),1e-12) && Close(Vector3Ops::SquaredModulus(transmitted.wo),1,1e-12),
			"near-normal low-index Snell transmission retains its tangent and has unit length");
	}
	const auto rough=RD::Draw(wi,1e-12,1e-12,1e-10,0.2,0.4,0,false);
	Check(rough.valid && !rough.transmission && Close(Vector3Ops::SquaredModulus(rough.wo),1,1e-12),
		"non-normal sampled micronormal also uses vector sine for low-index TIR");
}

static void ProbabilityAndFurnace()
{
	constexpr int nMu = 8, nPhi = 12, subdivisions = 24, samples = 240000;
	constexpr int bins = 2*nMu*nPhi;
	const Vector3 wi = Unit(0.3,0.1,1);
	for( const double eta : { 1.5, 2.0/3 } ) {
		std::array<double,bins> expected{};
		std::array<int,bins> observed{};
		double integralPdf = 0, integralEnergy = 0;
		for( int side=0; side<2; ++side ) for( int m=0; m<nMu*subdivisions; ++m ) {
			const double mu = (m+0.5)/(nMu*subdivisions);
			const double r = std::sqrt(1-mu*mu);
			for( int p=0; p<nPhi*subdivisions; ++p ) {
				const double phi = TWO_PI*(p+0.5)/(nPhi*subdivisions);
				const Vector3 wo(r*std::cos(phi),r*std::sin(phi),side ? -mu : mu);
				const auto ref = Reference(wi,wo,0.9,0.6,eta,false);
				const double domega = TWO_PI/(nMu*nPhi*subdivisions*subdivisions);
				expected[(side*nMu+m/subdivisions)*nPhi+p/subdivisions] += ref.pdf*domega;
				integralPdf += ref.pdf*domega;
				integralEnergy += ref.f*mu*domega;
			}
		}
		std::mt19937_64 rng(73017);
		const auto uniform = [&rng]() { return std::generate_canonical<double,53>(rng); };
		int accepted=0;
		double energy=0;
		for( int n=0; n<samples; ++n ) {
			const double u=uniform(), v=uniform(), lobe=uniform();
			const auto s=RD::Draw(wi,0.9,0.6,eta,u,v,lobe,false);
			if( !s.valid ) continue;
			++accepted; energy += s.weight;
			double phi=std::atan2(s.wo.y,s.wo.x); if(phi<0) phi+=TWO_PI;
			const int m=std::min(nMu-1,int(std::abs(s.wo.z)*nMu));
			const int p=std::min(nPhi-1,int(phi/TWO_PI*nPhi));
			++observed[((s.wo.z<0 ? 1:0)*nMu+m)*nPhi+p];
		}
		double l1=0;
		for(int b=0;b<bins;++b) l1+=std::abs(double(observed[b])/samples-expected[b]);
		std::cout << "eta=" << eta << " PDF integral=" << integralPdf << " accepted=" << double(accepted)/samples
			<< " histogram L1=" << l1 << " energy integral=" << integralEnergy << " sampled=" << energy/samples << '\n';
		Check( l1<0.025, "sampled directions match independent per-bin PDF integrals" );
		Check( std::abs(integralPdf-double(accepted)/samples)<0.01, "PDF integrates to accepted probability including null events" );
		Check( std::abs(integralEnergy-energy/samples)<0.01, "sampled furnace energy agrees with independent BSDF quadrature" );
		Check( integralEnergy>0 && integralEnergy<=1.001 && energy/samples<=1, "single-scatter furnace conserves importance energy" );
	}
}

int Run()
{
	ExactLimits();
	AdjacentIndicesAndEndpoints();
	EvaluationAndAdjoint();
	RefractionJacobian();
	BoundaryCases();
	ExtremeScaleArithmetic();
	LowIndexNearNormal();
	GrazingAdjacentIndicesAndDiskEndpoints();
	ScaledMaskingAndTinyDiskComponents();
	ProbabilityAndFurnace();
	std::cout << passed << " passed, " << failed << " failed\n";
	return failed ? 1 : 0;
}

} // namespace Suite_RoughDielectricKernelTest

// ============================================================================
//  Sub-suite: RoughDielectricMaterialTest (from RoughDielectricMaterialTest.cpp)
// ============================================================================
namespace Suite_RoughDielectricMaterialTest {
// Material boundary tests: scene construction, nested media, transport-mode
// scaling, spectral hero densities, editor rebind and snapshot isolation.

using namespace RISE;
using namespace RISE::Implementation;
namespace RD = MicrofacetUtils::RoughDielectric;
static int passed=0,failed=0;
static void Check(bool ok,const char* name) { if(ok) ++passed; else { ++failed; if(failed<15) std::cout<<"FAIL: "<<name<<'\n'; } }
static bool Close(Scalar a,Scalar b) { return std::isfinite(a) && std::isfinite(b) && std::abs(a-b)<1e-9*std::max(Scalar(1),std::max(std::abs(a),std::abs(b))); }
class Samples : public ISampler {
    std::mt19937_64 rng{20261116};
public:
    Scalar Get1D() override { return std::generate_canonical<Scalar,53>(rng); }
    Point2 Get2D() override { const Scalar a=Get1D(),b=Get1D(); return Point2(a,b); }
};
class ConstantSamples : public ISampler {
    const Scalar sample;
public:
    explicit ConstantSamples(Scalar value=0.5) : sample(value) {}
    Scalar Get1D() override { return sample; }
    Point2 Get2D() override { return Point2(sample,sample); }
};

// Two independent camera paths: a hero-only rough emitter and an ordinary
// four-lane emitter. This exercises the real rasterizer's bundle accumulation.
class AlternatingEmitterManager : public ObjectManager {
    const IMaterial& first;
    const IMaterial& second;
    const IObject* object;
    unsigned int& calls; // Script state belongs to the test, not the const manager.
public:
    AlternatingEmitterManager(const IMaterial& a,const IMaterial& b,const IObject* key,unsigned int& script)
        : ObjectManager(false,false,4,8),first(a),second(b),object(key),calls(script) {}
    void Reset() { calls=0; }
    unsigned int Calls() const { return calls; }
    void IntersectRay(RayIntersection& hit,bool,bool,bool) const override {
        if(hit.geometric.ray.origin.z<1) { hit.geometric.bHit=false; return; }
        hit.geometric.bHit=true;
        hit.geometric.range=1;
        hit.geometric.ptIntersection=Point3(0,0,0);
        hit.geometric.vNormal=hit.geometric.vGeomNormal=Vector3(0,0,1);
        hit.geometric.onb=OrthonormalBasis3D();
        hit.pMaterial=(calls++ % 2)==0 ? &first : &second;
        hit.pObject=object;
    }
};
class SpectralPixelProbe : public PathTracingSpectralRasterizer {
public:
    SpectralPixelProbe(IRayCaster* caster,unsigned int samples)
        : Rasterizer(nullptr),PixelBasedRasterizerHelper(caster),
          PathTracingSpectralRasterizer(caster,400,700,10000,samples,
            ManifoldSolverConfig(),AdaptiveSamplingConfig(),StabilityConfig(),false,true) {
        pIntegrator->SetMaxPathDepth(1);
    }
    using PathTracingSpectralRasterizer::IntegratePixelSpectral;
};
class SpectralIndex : public virtual IScalarPainter, public virtual Reference {
protected:
    ~SpectralIndex() override = default;
public:
    ScalarTriple GetValuesAt(const RayIntersectionGeometric&) const override { return ScalarTriple(1.5); }
    Scalar GetValueAtNM(const RayIntersectionGeometric&,Scalar nm) const override { return 1.3+(nm-400)*0.0005; }
};

static void Sampling(IMaterial& material,RayIntersectionGeometric& ri,IORStack& stack,Scalar eta,Scalar nm)
{
    Samples sampler;
    int reflect=0,transmit=0;
    for(int i=0;i<2500;++i) {
        ScatteredRayContainer rays;
        if(nm>0) material.GetSPF()->ScatterNM(ri,sampler,nm,rays,stack);
        else material.GetSPF()->Scatter(ri,sampler,rays,stack);
        Check(rays.Count()<=1,"stochastic single-ray selection");
        if(!rays.Count()) continue;
        const auto& ray=rays[0];
        const Scalar pdf=nm>0 ? material.GetSPF()->PdfNM(ri,ray.ray.Dir(),nm,stack) : material.GetSPF()->Pdf(ri,ray.ray.Dir(),stack);
        Check(Close(pdf,ray.pdf) && pdf>0 && !ray.isDelta,"aggregate query PDF equals sample density");
        const Vector3 wi=Vector3Ops::Normalize(-ri.ray.Dir());
        const Vector3 wo=ray.ray.Dir();
        const auto expected=RoughDielectricEnergy::Model(wi,0.2,0.4,eta).Evaluate(wo,false);
        const Scalar weight=nm>0 ? ray.krayNM : ray.kray[0];
        Check(Close(weight,expected.weight),"sampler importance weight matches compensated kernel");
        const Scalar cosine=std::abs(wo.z);
        Scalar importance=0,radiance=0;
        {
            BSDFImportanceScope mode(true);
            importance=nm>0 ? material.GetBSDF()->valueStatefulNM(wo,ri,nm,&stack) : material.GetBSDF()->valueStateful(wo,ri,&stack)[0];
        }
        radiance=nm>0 ? material.GetBSDF()->valueStatefulNM(wo,ri,nm,&stack) : material.GetBSDF()->valueStateful(wo,ri,&stack)[0];
        Check(Close(weight,importance*cosine/pdf),"BSDF/SPF agreement in importance mode");
        if(ray.type==ScatteredRay::eRayRefraction) {
            ++transmit;
            Check(ray.ior_stack && Close(ray.ior_stack->top(),1.5),"transmission pushes target IOR");
            Check(Close(radiance,importance/(eta*eta)),"radiance BSDF applies eta scaling once");
            Check(Close(weight*RadianceEtaScale(stack,ray.ior_stack),radiance*cosine/pdf),"integrator eta scaling matches BSDF");
        } else {
            ++reflect;
            Check(!ray.ior_stack && Close(radiance,importance),"reflection retains medium and transport value");
        }
        if(nm>0) {
            const Scalar heroPdf=pdf*0.7;
            Check(Close(material.GetSPF()->EvaluateKrayNM(ri,wo,ray.type,nm,stack,heroPdf),importance*cosine/heroPdf),"HWSS uses hero density, not companion density");
            Check(Close(material.GetSPF()->EvaluateLobeFNM(ri,wo,ray.type,nm,stack),importance),"BDPT spectral replay uses importance BSDF");
            Scalar split[5];
            Check(material.GetBSDF()->valueByScatterTypeNM(wo,ri,nm,&stack,split) && Close(split[ray.type],radiance),"spectral connection type split");
        } else {
            RISEPel split[5];
            Check(material.GetBSDF()->valueByScatterType(wo,ri,&stack,split) && Close(split[ray.type][0],radiance),"RGB connection type split");
        }
    }
    Check(reflect>0 && transmit>1500,"both Fresnel branches are exercised");
}

int Run()
{
    auto* ior=new UniformScalarPainter(1.5);
    auto* ax=new UniformScalarPainter(0.2);
    auto* ay=new UniformScalarPainter(0.4);
    IMaterial* material=nullptr;
    Check(RISE_API_CreateRoughDielectricMaterial(&material,*ior,*ax,*ay),"public API creates material");
    Check(!RISE_API_CreateRoughDielectricMaterial(nullptr,*ior,*ax,*ay),"null output refused");
    RayIntersectionGeometric ri(Ray(Point3(0,0,1),Vector3(0,0,-1)),nullRasterizerState);
    ri.bHit=true; ri.ptIntersection=Point3(0,0,0); ri.vNormal=ri.vGeomNormal=Vector3(0,0,1);
    // Object identity keys are never dereferenced on this closed-interface path.
    const IObject* key=reinterpret_cast<const IObject*>(ior);
    IORStack air(1); air.SetCurrentObject(key);
    Sampling(*material,ri,air,1.5,0);
    IORStack water(1.33); water.SetCurrentObject(key);
    Sampling(*material,ri,water,1.5/1.33,0);
    Sampling(*material,ri,air,1.5,550);
    auto info=material->GetSpecularInfo(ri,air);
    Check(info.valid && info.canRefract && !info.isSpecular && !info.clearTransmission && info.ior==1.5,"rough interface advertises index without ballistic transmission");
    Check(material->ScattersFullSphere() && material->HasConnectionTypeSplit(),"transmitting NEE and connection type support");

    Samples sampler;
    IORStack inside(1.33); inside.SetCurrentObject(key); inside.push(1.5);
    bool exited=false;
    for(int i=0;i<100 && !exited;++i) {
        ScatteredRayContainer rays; material->GetSPF()->Scatter(ri,sampler,rays,inside);
        if(rays.Count() && rays[0].type==ScatteredRay::eRayRefraction) {
            exited=true;
            Check(rays[0].ior_stack && Close(rays[0].ior_stack->top(),1.33) && !rays[0].ior_stack->containsCurrent(),"exit restores enclosing medium");
            const auto expected=RoughDielectricEnergy::Model(Vector3(0,0,1),0.2,0.4,1.33/1.5).Evaluate(rays[0].ray.Dir(),false);
            Check(Close(rays[0].kray[0],expected.weight),"exit samples enclosing/material IOR ratio");
        }
    }
    Check(exited && inside.containsCurrent() && inside.top()==1.5,"sampling never mutates input stack");

    auto* spectral=new SpectralIndex;
    auto* rough=dynamic_cast<RoughDielectricMaterial*>(material);
    rough->SetIOR(*spectral);
    for(Scalar nm : {Scalar(450),Scalar(700)}) {
        ScatteredRayContainer rays; rough->GetSPF()->ScatterNM(ri,sampler,nm,rays,air);
        Check(rays.Count()==1,"spectral direction sampled");
        if(rays.Count()) {
            const auto& ray=rays[0];
            const Scalar index=spectral->GetValueAtNM(ri,nm);
            const auto expected=RoughDielectricEnergy::Model(Vector3(0,0,1),0.2,0.4,index).Evaluate(ray.ray.Dir(),false);
            Check(Close(ray.krayNM,expected.weight) && Close(ray.pdf,expected.pdf),"NM sampler preserves wavelength-dependent IOR");
            const Scalar companion=material->GetSPF()->EvaluateKrayNM(ri,ray.ray.Dir(),ray.type,600,air,ray.pdf);
            const Scalar f=RoughDielectricEnergy::Model(Vector3(0,0,1),0.2,0.4,1.4).Evaluate(ray.ray.Dir(),false).f;
            Check(Close(companion,f*std::abs(ray.ray.Dir().z)/ray.pdf),"HWSS dispersive companion is evaluated at its own IOR");
        }
    }
    rough->SetIOR(*ior);
    const IMaterial* snapshot=CloneMaterialForSnapshot(material);
    Check(snapshot!=material,"snapshot owns independent material");
    auto* other=new UniformScalarPainter(1.7);
    Check(MaterialIntrospection::SetSlot(*material,"ior",nullptr,other),"editor scalar rebind supported");
    Check(snapshot->GetSpecularInfo(ri,air).ior==1.5 && material->GetSpecularInfo(ri,air).ior==1.7,"snapshot preserves prior index");
    Check(MaterialIntrospection::GetSlot(*material,"alphay").scalarPainter==ay,"editor slot readback");
    Check(!MaterialIntrospection::SetSlot(*material,"tau",nullptr,other),"unknown slots refused");
    auto* rgb=new RGBScalarPainter(1.4,1.5,1.6);
    IMaterial* rejected=nullptr;
    Check(!RISE_API_CreateRoughDielectricMaterial(&rejected,*rgb,*ax,*ay) && !rejected,"per-channel IOR refused at API boundary");
    Check(!MaterialIntrospection::SetSlot(*material,"ior",nullptr,rgb),"editor enforces single-scalar IOR");
    IScalarPainter* measured=nullptr;
    RISE_API_CreateSellmeierScalarPainter(&measured,1.03961212,0.231792344,1.01046945,
        0.00600069867,0.0200179144,103.560653);
    Check(MaterialIntrospection::SetSlot(*material,"ior",nullptr,measured),"editor accepts spectral curve through a single-scalar view");
    Check(Close(material->GetSpecularInfoNM(ri,air,450).ior,measured->GetValueAtNM(ri,450)) &&
        Close(material->GetSpecularInfo(ri,air).ior,measured->GetValuesAt(ri).v[1]),"editor view retains spectral curve and representative RGB sample");
    safe_release(measured);

    // The geometric gate must be identical on the sampled and queried laws.
    rough->SetIOR(*ior);
    ri.vGeomNormal=Vector3Ops::Normalize(Vector3(1,0,0.1));
    const Vector3 blocked=Vector3Ops::Normalize(Vector3(-1,0,0.1));
    Check(material->GetSPF()->Pdf(ri,blocked,air)==0 && material->GetBSDF()->valueStateful(blocked,ri,&air)[0]==0,"geometric horizon gates value and PDF together");
    ri.vGeomNormal=Vector3(0,0,1);
    auto* equal=new UniformScalarPainter(1);
    rough->SetIOR(*equal);
    ScatteredRayContainer delta; rough->GetSPF()->Scatter(ri,sampler,delta,air);
    Check(delta.Count()==1 && delta[0].isDelta && delta[0].pdf==0 && delta[0].kray[0]==1,"equal indices retain straight-through unit delta");
    const auto matchedInfo=material->GetSpecularInfo(ri,air);
    Check(matchedInfo.valid && matchedInfo.isSpecular && matchedInfo.clearTransmission,"equal-index metadata agrees with exact delta scattering");
    if(delta.Count()) Check(material->GetSPF()->EvaluateKrayNM(ri,delta[0].ray.Dir(),delta[0].type,550,air,0)==1,"equal-index HWSS delta replay");
    rough->SetIOR(*ior); safe_release(equal);

    IJob* jobBase=nullptr; RISE_CreateJob(&jobBase);
    auto* job=dynamic_cast<Job*>(jobBase);
    auto* priv=dynamic_cast<IJobPriv*>(jobBase);
    const std::string path=TestSupport::ScratchTestRoot("rough_dielectric_")+".RISEscene";
    {
        std::ofstream scene(path);
        scene<<"RISE ASCII SCENE 7\nrough_dielectric_material\n{\nname default_glass\n}\n"
            <<"rough_dielectric_material\n{\nname authored_glass\nior 1.5\nalphax 0.2\nalphay 0.4\n}\n"
            <<"sphere_geometry\n{\nname sphere\nradius 1\n}\nstandard_object\n{\nname solid\ngeometry sphere\nmaterial authored_glass\n}\n"
            <<"standard_shader\n{\nname global\nshaderop DefaultPathTracing\n}\n"
            <<"uniformcolor_painter\n{\nname white\ncolor 1 1 1\n}\nlambertian_luminaire_material\n{\nname glow\nexitance white\nscale 10\nmaterial none\n}\n"
            <<"sphere_geometry\n{\nname bulb\nradius 0.9\n}\nstandard_object\n{\nname emitter\ngeometry bulb\nmaterial glow\n}\n";
        scene<<"film\n{\nwidth 1\nheight 1\n}\npinhole_camera\n{\nlocation 0 0 3\nlookat 0 0 0\nup 0 1 0\nfov 40\n}\n"
            <<"lambertian_luminaire_material\n{\nname rough_glow\nexitance white\nscale 2\nmaterial authored_glass\n}\n";
    }
    Check(priv && priv->LoadAsciiSceneViaCst(path.c_str()),"native chunk parses through CST and Job");
    std::remove(path.c_str());
    auto* parsed=job->GetMaterials()->GetItem("authored_glass");
    Check(parsed && parsed->GetSPF()->Pdf(ri,Vector3(0,0,1),air)>0,"parsed material reaches rough BSDF");
    auto* defaults=dynamic_cast<RoughDielectricMaterial*>(job->GetMaterials()->GetItem("default_glass"));
    Check(defaults && defaults->GetIOR().GetValuesAt(ri).v[0]==1.5 && defaults->GetAlphaX().GetValuesAt(ri).v[0]==0.2,"parser defaults match advertised physical values");
    IORStack seeded(1);
    IORStackSeeding::SeedFromPoint(seeded,Point3(0,0,0),*job->GetScene());
    Check(Close(seeded.top(),1.5) && seeded.Depth()==2,"camera/light origins inside rough solids seed the interior IOR");
    auto* caster=new RayCaster(true,8,*job->GetShaders()->GetItem("global"),true);
    caster->AttachScene(job->GetScene());
    auto* parsedRough=dynamic_cast<RoughDielectricMaterial*>(parsed);
    auto* matchedIndex=new UniformScalarPainter(1);
    parsedRough->SetIOR(*matchedIndex);
    RISEPel visibility;
    Check(!caster->CastShadowRayTransmittance(Ray(Point3(0.95,0,3),Vector3(0,0,-1)),6,false,0,visibility) &&
        Close(visibility[0],1),"delta-light shadow walk sees through an index-matched rough solid");
    safe_release(matchedIndex);
    parsedRough->SetIOR(*spectral);
    RayIntersection hit(Ray(Point3(0,0,3),Vector3(0,0,-1)),nullRasterizerState);
    job->GetScene()->GetObjects()->IntersectRay(hit,true,true,false);
    Check(hit.geometric.bHit && hit.pMaterial==parsed,"integrator fixture starts at rough interface");
    RandomNumberGenerator rng( 42u );
    RuntimeContext rc(rng,RuntimeContext::PASS_NORMAL,false);
    RandomNumberGenerator rng2( 42u );
    RuntimeContext rc2(rng2,RuntimeContext::PASS_NORMAL,false);
    ConstantSamples fixed;
    auto* pt=new PathTracingIntegrator(ManifoldSolverConfig(),StabilityConfig());
    pt->SetMaxPathDepth(2);
    SampledWavelengths wavelengths=SampledWavelengths::SampleEquidistant(0.5,400,700);
    Scalar bundle[SampledWavelengths::N];
    IORStack originStack(1);
    pt->IntegrateFromHitHWSS(rc,nullRasterizerState,hit,wavelengths,*job->GetScene(),*caster,fixed,nullptr,
        0,originStack,0,true,1,IRayCaster::RAY_STATE::eRayView,0,0,0,0,0,0,bundle);
    const Scalar single=pt->IntegrateFromHitNM(rc2,nullRasterizerState,hit,wavelengths.lambda[0],*job->GetScene(),*caster,fixed,nullptr,
        0,originStack,0,1,true,1,IRayCaster::RAY_STATE::eRayView,0,0,0,0,0,0,false,false);
    Check(wavelengths.NumActive()==1,"live HWSS terminates companions before sharing hero medium state");
    Check(single>0 && Close(bundle[0],single),"live HWSS hero radiance agrees with single-wavelength PT");
    std::vector<BDPTVertex> vertices(1);
    vertices[0].type=BDPTVertex::SURFACE; vertices[0].pMaterial=parsed; vertices[0].isDelta=false;
    Check(BDPTIntegrator::HasDispersiveDeltaVertex(vertices,550,450),"BDPT/VCM/MLT shared gate rejects rough companion replay");

    auto* clearIndex=new UniformScalarPainter(1);
    auto* noExtinction=new UniformScalarPainter(0);
    auto* noWarp=new UniformScalarPainter(1000000);
    auto* clearBottom=new DielectricMaterial(*clearIndex,*clearIndex,*noWarp,false);
    auto* composite=new CompositeMaterial(*parsedRough,*clearBottom,8,8,8,8,8,0,*noExtinction);
    Check(RoughDielectricRequiresHeroOnlyHWSS(composite),"composite caches rough top requirement");
    auto* nested=new CompositeMaterial(*clearBottom,*composite,8,8,8,8,8,0,*noExtinction);
    Check(RoughDielectricRequiresHeroOnlyHWSS(nested),"nested composite propagates rough bottom requirement");
    auto* controlComposite=new CompositeMaterial(*clearBottom,*clearBottom,8,8,8,8,8,0,*noExtinction);
    Check(!RoughDielectricRequiresHeroOnlyHWSS(controlComposite),"ordinary composite preserves companion capability");
    hit.pMaterial=composite;
    bool positiveComposite=false;
    for(Scalar value : {0.01,0.05,0.15,0.3,0.5,0.7,0.9}) {
        ConstantSamples compositeSamples(value);
        wavelengths=SampledWavelengths::SampleEquidistant(0.5,400,700);
        pt->IntegrateFromHitHWSS(rc,nullRasterizerState,hit,wavelengths,*job->GetScene(),*caster,compositeSamples,nullptr,
            0,originStack,0,true,1,IRayCaster::RAY_STATE::eRayView,0,0,0,0,0,0,bundle);
        const Scalar compositeSingle=pt->IntegrateFromHitNM(rc,nullRasterizerState,hit,wavelengths.lambda[0],*job->GetScene(),*caster,compositeSamples,nullptr,
            0,originStack,0,1,true,1,IRayCaster::RAY_STATE::eRayView,0,0,0,0,0,0,false,false);
        Check(wavelengths.NumActive()==1,"live composite HWSS terminates hidden rough companions");
        Check(Close(bundle[0],compositeSingle),"live composite HWSS agrees with NM radiance");
        positiveComposite=positiveComposite || compositeSingle>0;
    }
    Check(positiveComposite,"composite regression exercises nonzero continuation");
    vertices[0].pMaterial=nested;
    Check(BDPTIntegrator::HasDispersiveDeltaVertex(vertices,550,450),"shared BDPT/VCM/MLT gate sees nested rough layers");
    safe_release(controlComposite); safe_release(nested); safe_release(composite);
    safe_release(clearBottom); safe_release(noWarp); safe_release(noExtinction); safe_release(clearIndex);

    // Exact counterexample: averaging A and B must give (A+B)/2, not
    // (A+4B)/5. Replay identical wavelength draws as two one-bundle calls.
    for(bool blackFirst : {false,true}) {
        unsigned int scriptPosition=0;
        auto* alternating=new AlternatingEmitterManager(blackFirst ? *parsedRough : *job->GetMaterials()->GetItem("rough_glow"),*job->GetMaterials()->GetItem("glow"),hit.pObject,scriptPosition);
        job->GetScene()->SetObjectManager(alternating);
        caster->AttachScene(job->GetScene());
        auto* oneBundle=new SpectralPixelProbe(caster,1);
        auto* twoBundles=new SpectralPixelProbe(caster,2);
        RandomNumberGenerator separateRng(12345),combinedRng(12345);
        RuntimeContext separateRC(separateRng,RuntimeContext::PASS_NORMAL,false);
        RuntimeContext combinedRC(combinedRng,RuntimeContext::PASS_NORMAL,false);
        const Point2 pixel(0.5,0.5);
        const XYZPel first=oneBundle->IntegratePixelSpectral(separateRC,nullRasterizerState,pixel,*job->GetScene(),fixed,nullptr);
        const XYZPel second=oneBundle->IntegratePixelSpectral(separateRC,nullRasterizerState,pixel,*job->GetScene(),fixed,nullptr);
        alternating->Reset();
        const XYZPel combined=twoBundles->IntegratePixelSpectral(combinedRC,nullRasterizerState,pixel,*job->GetScene(),fixed,nullptr);
        const XYZPel expected=(first+second)*0.5;
        Check(alternating->Calls()==2,"mixed fixture evaluates exactly two independent camera paths");
        Check((blackFirst ? first.Y==0 : first.Y>0) && second.Y>0,"mixed bundle fixture includes the intended black/nonblack path");
        Check(Close(combined.X,expected.X) && Close(combined.Y,expected.Y) && Close(combined.Z,expected.Z),"real spectral rasterizer averages mixed termination bundles equally");
        auto* noBundles=new SpectralPixelProbe(caster,0);
        const XYZPel empty=noBundles->IntegratePixelSpectral(combinedRC,nullRasterizerState,pixel,*job->GetScene(),fixed,nullptr);
        Check(empty.X==0 && empty.Y==0 && empty.Z==0,"zero requested bundles resolve to black");
        safe_release(noBundles); safe_release(twoBundles); safe_release(oneBundle); safe_release(alternating);
    }
    safe_release(pt); safe_release(caster);
    Check(!jobBase->AddRoughDielectricMaterial("bad","1.4 1.5 1.6","0.2","0.2"),"Job rejects ambiguous RGB scalar");
    auto* zero=new UniformScalarPainter(0);
    rough->SetAlphaX(*zero);
    ScatteredRayContainer invalid; rough->GetSPF()->Scatter(ri,sampler,invalid,air);
    Check(!invalid.Count() && rough->GetSPF()->Pdf(ri,Vector3(0,0,1),air)==0,"invalid per-hit width has null distribution");

    safe_release(zero); safe_release(jobBase); safe_release(rgb); safe_release(other);
    safe_release(snapshot); safe_release(spectral); safe_release(material);
    safe_release(ior); safe_release(ax); safe_release(ay);
    std::cout<<passed<<" passed, "<<failed<<" failed\n";
    return failed ? 1 : 0;
}

} // namespace Suite_RoughDielectricMaterialTest

int main(int argc, char** argv)
{
	const char* filter = nullptr;
	for (int i = 1; i + 1 < argc; ++i) {
		if (std::strcmp(argv[i], "--suite") == 0) filter = argv[i + 1];
	}
	int failures = 0;
	int ran = 0;
	if (!filter || std::strcmp(filter, "RoughDielectricEnergyTest") == 0) {
		++ran;
		std::printf("\n--- [RoughDielectricEnergyTest] ---\n");
		const int rc = Suite_RoughDielectricEnergyTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite RoughDielectricEnergyTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "RoughDielectricKernelTest") == 0) {
		++ran;
		std::printf("\n--- [RoughDielectricKernelTest] ---\n");
		const int rc = Suite_RoughDielectricKernelTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite RoughDielectricKernelTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "RoughDielectricMaterialTest") == 0) {
		++ran;
		std::printf("\n--- [RoughDielectricMaterialTest] ---\n");
		const int rc = Suite_RoughDielectricMaterialTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite RoughDielectricMaterialTest (rc=%d)\n", rc); }
	}
	if (ran == 0) {
		std::fprintf(stderr, "No sub-suite matched --suite filter\n");
		return 1;
	}
	std::printf("\n=== RoughDielectricSuiteTest: %d sub-suites ran, %d failed ===\n", ran, failures);
	return failures ? 1 : 0;
}
