//////////////////////////////////////////////////////////////////////
//
//  RoughDielectricMaterial.cpp - Energy-compensated rough dielectric
//    BSDF/SPF (RoughDielectricSurface) and IMaterial wrapper with
//    nested IORStack and open-sheet crossing resolution.
//
//  Tabs: 4
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "RoughDielectricMaterial.h"
#include "CompositeSPF.h"
#include "../Interfaces/ILog.h"
#include "../Utilities/MicrofacetUtils.h"
#include "../Utilities/RoughDielectricEnergy.h"
#include "../Utilities/IORStackSeeding.h"
#include "../Utilities/FiniteMath.h"
#include "../Interfaces/IContinuationClosure.h"

using namespace RISE;
using namespace RISE::Implementation;
namespace RD = MicrofacetUtils::RoughDielectric;

// Returns true when HWSS must disable companion wavelengths and trace hero-only
// through this SPF (rough dielectric refraction/dispersion or composite containing one).
bool RISE::Implementation::RoughDielectricRequiresHeroOnlySPF(const ISPF* spf)
{
    if(dynamic_cast<const RoughDielectricSurface*>(spf)) return true;
    const auto* composite=dynamic_cast<const CompositeSPF*>(spf);
    return composite && composite->RequiresHeroOnlyHWSS();
}

namespace {
Scalar Read(const IScalarPainter& p, const RayIntersectionGeometric& ri, Scalar nm)
{
    return nm > 0 ? p.GetValueAtNM(ri, nm) : p.GetValuesAt(ri).v[0];
}

// One crossing description is shared by value, density and sampling. In
// particular, an exit reads the enclosing index below the current object.
struct Crossing
{
    OrthonormalBasis3D frame;
    Vector3 wi, geom;
    Scalar index, ni, nt, eta, ax, ay;
    bool inside, valid;
    std::unique_ptr<IORStack> sheet;
    Scalar sheetFrom;

    Crossing(const RoughDielectricSurface& s, const RayIntersectionGeometric& ri,
        const IORStack* stack, Scalar nm) : frame(ri.onb), index(Read(s.GetIOR(), ri, nm)),
        ni(0), nt(0), eta(0), ax(Read(s.GetAlphaX(), ri, nm)), ay(Read(s.GetAlphaY(), ri, nm)),
        inside(false), valid(false), sheetFrom(1)
    {
        if(Vector3Ops::Dot(frame.w(), ri.ray.Dir()) > 0) frame.FlipW();
        const Vector3 incident = Vector3Ops::Normalize(-ri.ray.Dir());
        wi = Local(incident);
        geom = ri.HasTrueGeomSide() ? ri.UnflippedGeomNormal() : ri.vGeomNormal;
        if(Vector3Ops::SquaredModulus(geom) == 0) geom = frame.w();
        const bool back = Vector3Ops::Dot(geom, ri.ray.Dir()) > 0;
        if(Vector3Ops::Dot(geom, incident) < 0) geom = -geom;
        inside = ri.bProvablyNoInterior ? IORStackSeeding::OpenSheetBackFace(ri)
            : (stack ? stack->containsCurrent() : back);
        ni = inside ? index : (stack ? stack->top() : Scalar(1));
        nt = inside ? Scalar(1) : index;
        if(stack && ri.bProvablyNoInterior) {
            sheet.reset(new IORStack(*stack));
            const auto crossing = IORStackSeeding::ResolveOpenSheetCrossing(ri, index, *sheet, 0, nm);
            sheetFrom = crossing.etaFrom;
            ni = sheetFrom;
            nt = crossing.etaTo;
        } else if(inside && stack) {
            IORStack enclosing(*stack);
            enclosing.pop();
            nt = enclosing.top();
        }
        eta = nt / ni;
        valid = std::isfinite(index) && index > 0 && std::isfinite(ni) && ni > 0 &&
            std::isfinite(nt) && nt > 0 && std::isfinite(eta) && eta > 0 &&
            ax > 0 && ax <= 1 && ay > 0 && ay <= 1 && wi.z > 0;
    }
    Vector3 Local(const Vector3& v) const { return Vector3(Vector3Ops::Dot(v,frame.u()), Vector3Ops::Dot(v,frame.v()), Vector3Ops::Dot(v,frame.w())); }
    Vector3 World(const Vector3& v) const { return frame.u()*v.x + frame.v()*v.y + frame.w()*v.z; }
    bool Allowed(const Vector3& wo) const {
        // Clipped micronormal events remain null events; never renormalize the PDF.
        const Scalar z = Vector3Ops::Dot(wo,frame.w()), g = Vector3Ops::Dot(wo,geom);
        return valid && ((z > 0 && g > 0) || (z < 0 && g < 0));
    }
    ScatteredRay::ScatRayType Type(const Vector3& wo) const {
        return Vector3Ops::Dot(wo,frame.w()) > 0 ? ScatteredRay::eRayReflection : ScatteredRay::eRayRefraction;
    }
    RD::Evaluation Eval(const Vector3& wo, bool radiance) const {
        return Allowed(wo) ? RoughDielectricEnergy::Model(wi,ax,ay,eta).Evaluate(Local(Vector3Ops::Normalize(wo)),radiance) : RD::Evaluation();
    }
};

// Draws one reflection or refraction ray using 4 variates (u, v, lobe, technique)
// and updates ray.ior_stack on transmission. Equal-index crossings emit a delta ray.
void DrawRay(const RoughDielectricSurface& surface, const RayIntersectionGeometric& ri,
    ISampler& sampler, Scalar nm, ScatteredRayContainer& rays, const IORStack& stack)
{
    const Crossing c(surface, ri, &stack, nm);
    if(!c.valid) return;
    const Scalar u = sampler.Get1D(), v = sampler.Get1D(), lobe = sampler.Get1D(), technique=sampler.Get1D();
    // Integrators, including HWSS, apply their radiance eta scaling separately.
    const RD::Sample draw = RoughDielectricEnergy::Model(c.wi,c.ax,c.ay,c.eta).Draw(u,v,lobe,technique,false);
    // The equal-index delta is exactly straight, even after a rotated frame.
    const Vector3 wo = draw.delta ? Vector3Ops::Normalize(ri.ray.Dir()) : c.World(draw.wo);
    if(!draw.valid || !c.Allowed(wo)) return;
    ScatteredRay ray;
    ray.ray = Ray(ri.ptIntersection, wo);
    ray.type = draw.transmission ? ScatteredRay::eRayRefraction : ScatteredRay::eRayReflection;
    ray.isDelta = draw.delta;
    ray.pdf = draw.delta ? 0 : draw.pdf;
    ray.kray = RISEPel(draw.weight, draw.weight, draw.weight);
    ray.krayNM = draw.weight;
    if(draw.transmission) {
        ray.ior_stack = IORStackSeeding::NewTransmittedStack(stack, c.sheet.get(), c.sheetFrom, !c.inside, c.index);
    }
    rays.AddScatteredRay(ray);
}
}

RoughDielectricSurface::RoughDielectricSurface(const IScalarPainter& ior, const IScalarPainter& ax, const IScalarPainter& ay)
    : pIOR(&ior), pAlphaX(&ax), pAlphaY(&ay)
{ pIOR->addref(); pAlphaX->addref(); pAlphaY->addref(); }
RoughDielectricSurface::~RoughDielectricSurface()
{ safe_release(pIOR); safe_release(pAlphaX); safe_release(pAlphaY); }
void RoughDielectricSurface::SetIOR(const IScalarPainter& v) { v.addref(); safe_release(pIOR); pIOR=&v; }
void RoughDielectricSurface::SetAlphaX(const IScalarPainter& v) { v.addref(); safe_release(pAlphaX); pAlphaX=&v; }
void RoughDielectricSurface::SetAlphaY(const IScalarPainter& v) { v.addref(); safe_release(pAlphaY); pAlphaY=&v; }
RoughDielectricMaterial::RoughDielectricMaterial(const IScalarPainter& ior, const IScalarPainter& ax, const IScalarPainter& ay)
    : surface(new RoughDielectricSurface(ior,ax,ay))
{ GlobalLog()->PrintNew(surface,__FILE__,__LINE__,"rough dielectric surface"); }

//////////////////////////////////////////////////////////////////////
// BSDF / SPF / HWSS Evaluation
//////////////////////////////////////////////////////////////////////

RISEPel RoughDielectricSurface::value(const Vector3& wo, const RayIntersectionGeometric& ri) const
{ return valueStateful(wo,ri,nullptr); }
Scalar RoughDielectricSurface::valueNM(const Vector3& wo, const RayIntersectionGeometric& ri, Scalar nm) const
{ return valueStatefulNM(wo,ri,nm,nullptr); }
RISEPel RoughDielectricSurface::valueStateful(const Vector3& wo, const RayIntersectionGeometric& ri, const IORStack* stack) const
{ const Scalar f=Crossing(*this,ri,stack,0).Eval(wo,!BSDFImportanceModeFlag()).f; return RISEPel(f,f,f); }
Scalar RoughDielectricSurface::valueStatefulNM(const Vector3& wo, const RayIntersectionGeometric& ri, Scalar nm, const IORStack* stack) const
{ return Crossing(*this,ri,stack,nm).Eval(wo,!BSDFImportanceModeFlag()).f; }
bool RoughDielectricSurface::valueByScatterType(const Vector3& wo, const RayIntersectionGeometric& ri, const IORStack* stack, RISEPel out[5]) const
{ for(int i=0;i<5;++i) out[i]=RISEPel(0,0,0); out[Crossing(*this,ri,stack,0).Type(wo)]=valueStateful(wo,ri,stack); return true; }
bool RoughDielectricSurface::valueByScatterTypeNM(const Vector3& wo, const RayIntersectionGeometric& ri, Scalar nm, const IORStack* stack, Scalar out[5]) const
{ for(int i=0;i<5;++i) out[i]=0; out[Crossing(*this,ri,stack,nm).Type(wo)]=valueStatefulNM(wo,ri,nm,stack); return true; }
void RoughDielectricSurface::Scatter(const RayIntersectionGeometric& ri, ISampler& sampler, ScatteredRayContainer& rays, const IORStack& stack) const
{ DrawRay(*this,ri,sampler,0,rays,stack); }
void RoughDielectricSurface::ScatterNM(const RayIntersectionGeometric& ri, ISampler& sampler, Scalar nm, ScatteredRayContainer& rays, const IORStack& stack) const
{ DrawRay(*this,ri,sampler,nm,rays,stack); }
Scalar RoughDielectricSurface::Pdf(const RayIntersectionGeometric& ri, const Vector3& wo, const IORStack& stack) const
{ return Crossing(*this,ri,&stack,0).Eval(wo,false).pdf; }
Scalar RoughDielectricSurface::PdfNM(const RayIntersectionGeometric& ri, const Vector3& wo, Scalar nm, const IORStack& stack) const
{ return Crossing(*this,ri,&stack,nm).Eval(wo,false).pdf; }
SpecularInfo RoughDielectricSurface::GetSpecularInfo(const RayIntersectionGeometric& ri, const IORStack& stack) const
{ return GetSpecularInfoNM(ri,stack,0); }
SpecularInfo RoughDielectricSurface::GetSpecularInfoNM(const RayIntersectionGeometric& ri, const IORStack& stack, Scalar nm) const
{
    const Crossing c(*this,ri,&stack,nm);
    SpecularInfo info;
    info.valid = c.valid;
    info.canRefract = true;
    info.ior = c.index;
    // Equal indices remove the interface, regardless of its roughness.
    // Otherwise only advertise its interior index, without ballistic shadows.
    info.isSpecular = c.valid && c.eta == 1;
    info.clearTransmission = info.isSpecular;
    return info;
}
Scalar RoughDielectricSurface::EvaluateLobeFNM(const RayIntersectionGeometric& ri, const Vector3& wo, ScatteredRay::ScatRayType type, Scalar nm, const IORStack& stack) const
{ const Crossing c(*this,ri,&stack,nm); return type==c.Type(wo) ? c.Eval(wo,false).f : Scalar(0); }
Scalar RoughDielectricSurface::EvaluateKrayNM(const RayIntersectionGeometric& ri, const Vector3& wo, ScatteredRay::ScatRayType type, Scalar nm, const IORStack& stack) const
{
    const Crossing c(*this,ri,&stack,nm);
    if(type!=c.Type(wo) || !c.Allowed(wo)) return 0;
    if(c.eta==1) return type==ScatteredRay::eRayRefraction &&
        Vector3Ops::SquaredModulus(wo-Vector3Ops::Normalize(ri.ray.Dir()))==0 ? Scalar(1) : Scalar(0);
    return c.Eval(wo,false).weight;
}
// HWSS companion-wavelength weight: re-evaluates f * |cos(wo)| / pdfHero when
// a continuous hero PDF is provided; falls back to direct weight for delta events.
Scalar RoughDielectricSurface::EvaluateKrayNM(const RayIntersectionGeometric& ri, const Vector3& wo, ScatteredRay::ScatRayType type, Scalar nm, const IORStack& stack, Scalar pdfHero) const
{
    if(pdfHero<=0) return EvaluateKrayNM(ri,wo,type,nm,stack);
    const Crossing c(*this,ri,&stack,nm);
    return type==c.Type(wo) ? c.Eval(wo,false).f * std::abs(Vector3Ops::Dot(Vector3Ops::Normalize(wo),c.frame.w())) / pdfHero : Scalar(0);
}

//////////////////////////////////////////////////////////////////////
// Phase-B Continuation Closures for RoughDielectricMaterial (Pel & NM)
//////////////////////////////////////////////////////////////////////
namespace
{
	inline bool RDPositiveFinite( const Scalar v )
	{
		return RISE::IsFiniteDouble( v ) && v > Scalar( 0 );
	}

	template<class Value>
	inline Value RDBroadcast( const Scalar v );
	template<> inline Scalar  RDBroadcast<Scalar>( const Scalar v )  { return v; }
	template<> inline RISEPel RDBroadcast<RISEPel>( const Scalar v ) { return RISEPel( v, v, v ); }

	template<class Value, class SampleType>
	class RoughDielectricDeltaClosureBase
	{
	protected:
		Point3 ptIntersection;
		Vector3 straightDir;
		std::shared_ptr<IORStack> transmittedStack;
		ContinuationPathState pathState;

		RoughDielectricDeltaClosureBase(
			const Point3& pt, const Vector3& dir,
			const std::shared_ptr<IORStack>& nextStack,
			const ContinuationPathState& ps ) :
			ptIntersection( pt ), straightDir( dir ),
			transmittedStack( nextStack ), pathState( ps ) {}

		bool SampleImpl(
			const unsigned int mask, const Scalar /*xiLobe*/, const Point2& /*xiDirection*/,
			const Scalar xiRoulette, const bool applyRoulette,
			SampleType& sample ) const
		{
			sample = SampleType();
			if( ( mask & eContinuationLobeTransmission ) == 0u ) return false;
			sample.lobe = eContinuationLobeTransmission;
			sample.type = ScatteredRay::eRayRefraction;
			sample.singular = true;
			sample.ray = Ray( ptIntersection, straightDir );
			sample.horizonPassed = true;
			sample.pdf = Scalar( 0 );
			sample.reachPdf = Scalar( 0 );
			sample.throughput = RDBroadcast<Value>( Scalar( 1 ) );
			if( applyRoulette && pathState.pathDepth >= pathState.rrMinDepth ) {
				const Scalar denom = r_max( pathState.importance, pathState.rrThreshold );
				sample.survivalProbability = ( RISE::IsFiniteDouble( denom ) && denom > Scalar( 0 ) )
					? r_min( Scalar( 1 ), pathState.importance / denom ) : Scalar( 0 );
			} else {
				sample.survivalProbability = Scalar( 1 );
			}
			sample.rouletteSurvived = sample.survivalProbability > Scalar( 0 ) &&
				( !applyRoulette || xiRoulette < sample.survivalProbability );
			if( sample.rouletteSurvived && applyRoulette && sample.survivalProbability < Scalar( 1 ) ) {
				sample.throughput = RDBroadcast<Value>( Scalar( 1 ) / sample.survivalProbability );
			}
			sample.hasIORStackTransition = static_cast<bool>( transmittedStack );
			sample.nextIORStack = transmittedStack;
			return true;
		}
	};

	class RoughDielectricDeltaPel final :
		public virtual IContinuationClosurePel,
		public virtual Reference,
		private RoughDielectricDeltaClosureBase<RISEPel, ContinuationSamplePel>
	{
	public:
		RoughDielectricDeltaPel(
			const Point3& pt, const Vector3& dir,
			const std::shared_ptr<IORStack>& nextStack,
			const ContinuationPathState& ps ) :
			RoughDielectricDeltaClosureBase<RISEPel, ContinuationSamplePel>( pt, dir, nextStack, ps ) {}
		unsigned int GetLobeMask() const override { return eContinuationLobeTransmission; }
		Scalar GetSelectionMass( unsigned int lobe ) const override { return lobe == eContinuationLobeTransmission ? Scalar( 1 ) : Scalar( 0 ); }
		Scalar BasePdf( unsigned int, const Vector3& ) const override { return Scalar( 0 ); }
		bool PassesHorizon( unsigned int, const Vector3& ) const override { return false; }
		RISEPel EvaluateSubset( unsigned int, const Vector3& ) const override { return RISEPel( 0, 0, 0 ); }
		Scalar PdfMarginal( unsigned int, const Vector3& ) const override { return Scalar( 0 ); }
		Scalar PdfReachMarginal( unsigned int, const Vector3& ) const override { return Scalar( 0 ); }
		Scalar PdfMarchMarginal( unsigned int, const Vector3& ) const override { return Scalar( 0 ); }
		bool HasContinuousLobes() const override { return false; }
		bool SupportsPerLobeGuiding() const override { return false; }
		bool SampleSubset(
			unsigned int mask, Scalar xiLobe, const Point2& xiDirection,
			Scalar xiRoulette, bool applyRoulette,
			ContinuationSamplePel& sample ) const override
		{
			return SampleImpl( mask, xiLobe, xiDirection, xiRoulette, applyRoulette, sample );
		}
	};

	class RoughDielectricDeltaNM final :
		public virtual IContinuationClosureNM,
		public virtual Reference,
		private RoughDielectricDeltaClosureBase<Scalar, ContinuationSampleNM>
	{
	public:
		RoughDielectricDeltaNM(
			const Point3& pt, const Vector3& dir,
			const std::shared_ptr<IORStack>& nextStack,
			const ContinuationPathState& ps ) :
			RoughDielectricDeltaClosureBase<Scalar, ContinuationSampleNM>( pt, dir, nextStack, ps ) {}
		unsigned int GetLobeMask() const override { return eContinuationLobeTransmission; }
		Scalar GetSelectionMass( unsigned int lobe ) const override { return lobe == eContinuationLobeTransmission ? Scalar( 1 ) : Scalar( 0 ); }
		Scalar BasePdf( unsigned int, const Vector3& ) const override { return Scalar( 0 ); }
		bool PassesHorizon( unsigned int, const Vector3& ) const override { return false; }
		Scalar EvaluateSubset( unsigned int, const Vector3& ) const override { return Scalar( 0 ); }
		Scalar PdfMarginal( unsigned int, const Vector3& ) const override { return Scalar( 0 ); }
		Scalar PdfReachMarginal( unsigned int, const Vector3& ) const override { return Scalar( 0 ); }
		Scalar PdfMarchMarginal( unsigned int, const Vector3& ) const override { return Scalar( 0 ); }
		bool HasContinuousLobes() const override { return false; }
		bool SupportsPerLobeGuiding() const override { return false; }
		bool SampleSubset(
			unsigned int mask, Scalar xiLobe, const Point2& xiDirection,
			Scalar xiRoulette, bool applyRoulette,
			ContinuationSampleNM& sample ) const override
		{
			return SampleImpl( mask, xiLobe, xiDirection, xiRoulette, applyRoulette, sample );
		}
	};

	template<class Value, class SampleType>
	class RoughDielectricClosureBase
	{
	protected:
		Point3 ptIntersection;
		Vector3 rayDir;
		OrthonormalBasis3D frame;
		Vector3 geom;
		RoughDielectricEnergy::Model model;
		std::shared_ptr<IORStack> transmittedStack;
		ContinuationPathState pathState;

		RoughDielectricClosureBase(
			const Point3& pt, const Vector3& dir,
			const OrthonormalBasis3D& f, const Vector3& g,
			const RoughDielectricEnergy::Model& m,
			const std::shared_ptr<IORStack>& nextStack,
			const ContinuationPathState& ps ) :
			ptIntersection( pt ), rayDir( dir ), frame( f ), geom( g ),
			model( m ), transmittedStack( nextStack ), pathState( ps ) {}

		Vector3 Local( const Vector3& v ) const
		{
			return Vector3(
				Vector3Ops::Dot( v, frame.u() ),
				Vector3Ops::Dot( v, frame.v() ),
				Vector3Ops::Dot( v, frame.w() ) );
		}

		Vector3 World( const Vector3& v ) const
		{
			return frame.u() * v.x + frame.v() * v.y + frame.w() * v.z;
		}

		bool Allowed( const Vector3& wo ) const
		{
			const Scalar z = Vector3Ops::Dot( wo, frame.w() );
			const Scalar g = Vector3Ops::Dot( wo, geom );
			return ( z > Scalar( 0 ) && g > Scalar( 0 ) ) ||
				( z < Scalar( 0 ) && g < Scalar( 0 ) );
		}

		unsigned int HemisphereLobe( const Vector3& wo ) const
		{
			const Scalar z = Vector3Ops::Dot( wo, frame.w() );
			if( z > Scalar( 0 ) ) return eContinuationLobeGlossy;
			if( z < Scalar( 0 ) ) return eContinuationLobeTransmission;
			return eContinuationLobeNone;
		}

		unsigned int LobeMask() const
		{
			return static_cast<unsigned int>( eContinuationLobeGlossy ) |
				static_cast<unsigned int>( eContinuationLobeTransmission );
		}

		bool PassesLobeHorizon( const unsigned int lobe, const Vector3& direction ) const
		{
			const Vector3 wo = Vector3Ops::Normalize( direction );
			return Allowed( wo ) && ( HemisphereLobe( wo ) == lobe );
		}

		bool ResolveOutgoingStack( const Vector3& direction, IORStack& outStack ) const
		{
			if( !transmittedStack ) return false;
			const Vector3 wo = Vector3Ops::Normalize( direction );
			if( Vector3Ops::Dot( wo, frame.w() ) < Scalar( 0 ) ) {
				outStack = *transmittedStack;
				return true;
			}
			return false;
		}

		Scalar LobeBasePdf( const unsigned int lobe, const Vector3& direction ) const
		{
			const Vector3 wo = Vector3Ops::Normalize( direction );
			if( HemisphereLobe( wo ) != lobe ) return Scalar( 0 );
			const RD::Evaluation eval = model.Evaluate( Local( wo ), true );
			return ( eval.positiveDensity && RDPositiveFinite( eval.pdf ) ) ? eval.pdf : Scalar( 0 );
		}

		Value Evaluate( const unsigned int mask, const Vector3& direction ) const
		{
			const Vector3 wo = Vector3Ops::Normalize( direction );
			if( !Allowed( wo ) ) return RDBroadcast<Value>( Scalar( 0 ) );
			const unsigned int lobe = HemisphereLobe( wo );
			if( ( mask & lobe ) == 0u ) return RDBroadcast<Value>( Scalar( 0 ) );
			const RD::Evaluation eval = model.Evaluate( Local( wo ), true );
			return ( RISE::IsFiniteDouble( eval.f ) && eval.f > Scalar( 0 ) )
				? RDBroadcast<Value>( eval.f ) : RDBroadcast<Value>( Scalar( 0 ) );
		}

		Scalar Pdf( const unsigned int mask, const Vector3& direction ) const
		{
			const Vector3 wo = Vector3Ops::Normalize( direction );
			if( !Allowed( wo ) ) return Scalar( 0 );
			const unsigned int lobe = HemisphereLobe( wo );
			if( ( mask & lobe ) == 0u ) return Scalar( 0 );
			const RD::Evaluation eval = model.Evaluate( Local( wo ), true );
			return ( eval.positiveDensity && RDPositiveFinite( eval.pdf ) ) ? eval.pdf : Scalar( 0 );
		}

		Scalar WeightForDirection( const unsigned int mask, const Vector3& direction, Scalar& outPdf ) const
		{
			outPdf = Scalar( 0 );
			const Vector3 wo = Vector3Ops::Normalize( direction );
			if( !Allowed( wo ) ) return Scalar( 0 );
			const unsigned int lobe = HemisphereLobe( wo );
			if( ( mask & lobe ) == 0u ) return Scalar( 0 );
			const RD::Evaluation eval = model.Evaluate( Local( wo ), true );
			if( !eval.positiveDensity || !RDPositiveFinite( eval.pdf ) ||
				!RDPositiveFinite( eval.weight ) ) {
				return Scalar( 0 );
			}
			outPdf = eval.pdf;
			return eval.weight;
		}

		Scalar SurvivalProb( const unsigned int mask, const Vector3& direction ) const
		{
			Scalar pdf = Scalar( 0 );
			const Scalar w = WeightForDirection( mask, direction, pdf );
			if( !( w > Scalar( 0 ) ) ) return Scalar( 0 );
			if( pathState.pathDepth < pathState.rrMinDepth ) return Scalar( 1 );
			const Scalar denom = r_max( pathState.importance, pathState.rrThreshold );
			if( !RISE::IsFiniteDouble( denom ) || denom <= Scalar( 0 ) ) return Scalar( 0 );
			return r_min( Scalar( 1 ), pathState.importance * w / denom );
		}

		Scalar MarchPdf( const unsigned int mask, const Vector3& direction ) const
		{
			Scalar pdf = Scalar( 0 );
			const Scalar w = WeightForDirection( mask, direction, pdf );
			return w > Scalar( 0 ) ? pdf : Scalar( 0 );
		}

		Scalar ReachPdf( const unsigned int mask, const Vector3& direction ) const
		{
			return Pdf( mask, direction ) * SurvivalProb( mask, direction );
		}

		bool SampleImpl(
			const unsigned int mask, const Scalar xiLobe, const Point2& xiDirection,
			const Scalar xiRoulette, const bool applyRoulette,
			SampleType& sample ) const
		{
			sample = SampleType();
			if( ( mask & LobeMask() ) == 0u ) return false;

			const RD::Sample draw = model.DrawFrom3( xiDirection.x, xiDirection.y, xiLobe, true );
			if( !draw.valid ) {
				sample.horizonPassed = false;
				return true;
			}
			const Vector3 wo = draw.delta
				? Vector3Ops::Normalize( rayDir )
				: Vector3Ops::Normalize( World( draw.wo ) );
			const unsigned int lobe = draw.transmission
				? eContinuationLobeTransmission : eContinuationLobeGlossy;

			sample.lobe = lobe;
			sample.type = draw.transmission ? ScatteredRay::eRayRefraction : ScatteredRay::eRayReflection;
			sample.singular = draw.delta;
			sample.ray = Ray( ptIntersection, wo );
			// Exact sub-density reject-to-null for both geometric horizon and capped hemispheres.
			sample.horizonPassed = Allowed( wo ) && ( ( mask & lobe ) != 0u );
			if( !sample.horizonPassed ) return true;

			Scalar evalPdf = Scalar( 0 );
			const Scalar evalWeight = WeightForDirection( mask, wo, evalPdf );
			if( !( evalWeight > Scalar( 0 ) ) || !RDPositiveFinite( evalPdf ) ) {
				sample.pdf = Scalar( 0 );
				sample.reachPdf = Scalar( 0 );
				sample.survivalProbability = Scalar( 0 );
				sample.rouletteSurvived = false;
				return true;
			}

			sample.response = Evaluate( mask, wo );
			sample.pdf = evalPdf;
			Scalar w = evalWeight;
			sample.survivalProbability = applyRoulette ? SurvivalProb( mask, wo ) : Scalar( 1 );
			sample.reachPdf = sample.pdf * sample.survivalProbability;
			sample.rouletteSurvived = sample.survivalProbability > Scalar( 0 ) &&
				( !applyRoulette || xiRoulette < sample.survivalProbability );
			if( sample.rouletteSurvived && applyRoulette && sample.survivalProbability < Scalar( 1 ) ) {
				w /= sample.survivalProbability;
			}
			sample.throughput = RDBroadcast<Value>( w );
			if( draw.transmission && transmittedStack ) {
				sample.hasIORStackTransition = true;
				sample.nextIORStack = transmittedStack;
			}
			return true;
		}
	};

	class RoughDielectricPelClosure final :
		public virtual IContinuationClosurePel,
		public virtual Reference,
		private RoughDielectricClosureBase<RISEPel, ContinuationSamplePel>
	{
	public:
		RoughDielectricPelClosure(
			const Point3& pt, const Vector3& dir,
			const OrthonormalBasis3D& f, const Vector3& g,
			const RoughDielectricEnergy::Model& m,
			const std::shared_ptr<IORStack>& nextStack,
			const ContinuationPathState& ps ) :
			RoughDielectricClosureBase<RISEPel, ContinuationSamplePel>( pt, dir, f, g, m, nextStack, ps ) {}
		unsigned int GetLobeMask() const override { return LobeMask(); }
		Scalar GetSelectionMass( unsigned int lobe ) const override
		{ return ( lobe == eContinuationLobeGlossy || lobe == eContinuationLobeTransmission ) ? Scalar( 0.5 ) : Scalar( 0 ); }
		Scalar BasePdf( unsigned int lobe, const Vector3& direction ) const override { return LobeBasePdf( lobe, direction ); }
		bool PassesHorizon( unsigned int lobe, const Vector3& direction ) const override { return PassesLobeHorizon( lobe, direction ); }
		RISEPel EvaluateSubset( unsigned int mask, const Vector3& direction ) const override { return Evaluate( mask, direction ); }
		Scalar PdfMarginal( unsigned int mask, const Vector3& direction ) const override { return Pdf( mask, direction ); }
		Scalar PdfReachMarginal( unsigned int mask, const Vector3& direction ) const override { return ReachPdf( mask, direction ); }
		Scalar PdfMarchMarginal( unsigned int mask, const Vector3& direction ) const override { return MarchPdf( mask, direction ); }
		bool SupportsPerLobeGuiding() const override { return false; }
		bool ResolveOutgoingIORStack( const Vector3& direction, IORStack& outStack ) const override
		{ return ResolveOutgoingStack( direction, outStack ); }
		bool SampleSubset(
			unsigned int mask, Scalar xiLobe, const Point2& xiDirection,
			Scalar xiRoulette, bool applyRoulette,
			ContinuationSamplePel& sample ) const override
		{
			return SampleImpl( mask, xiLobe, xiDirection, xiRoulette, applyRoulette, sample );
		}
	};

	class RoughDielectricNMClosure final :
		public virtual IContinuationClosureNM,
		public virtual Reference,
		private RoughDielectricClosureBase<Scalar, ContinuationSampleNM>
	{
	public:
		RoughDielectricNMClosure(
			const Point3& pt, const Vector3& dir,
			const OrthonormalBasis3D& f, const Vector3& g,
			const RoughDielectricEnergy::Model& m,
			const std::shared_ptr<IORStack>& nextStack,
			const ContinuationPathState& ps ) :
			RoughDielectricClosureBase<Scalar, ContinuationSampleNM>( pt, dir, f, g, m, nextStack, ps ) {}
		unsigned int GetLobeMask() const override { return LobeMask(); }
		Scalar GetSelectionMass( unsigned int lobe ) const override
		{ return ( lobe == eContinuationLobeGlossy || lobe == eContinuationLobeTransmission ) ? Scalar( 0.5 ) : Scalar( 0 ); }
		Scalar BasePdf( unsigned int lobe, const Vector3& direction ) const override { return LobeBasePdf( lobe, direction ); }
		bool PassesHorizon( unsigned int lobe, const Vector3& direction ) const override { return PassesLobeHorizon( lobe, direction ); }
		Scalar EvaluateSubset( unsigned int mask, const Vector3& direction ) const override { return Evaluate( mask, direction ); }
		Scalar PdfMarginal( unsigned int mask, const Vector3& direction ) const override { return Pdf( mask, direction ); }
		Scalar PdfReachMarginal( unsigned int mask, const Vector3& direction ) const override { return ReachPdf( mask, direction ); }
		Scalar PdfMarchMarginal( unsigned int mask, const Vector3& direction ) const override { return MarchPdf( mask, direction ); }
		bool SupportsPerLobeGuiding() const override { return false; }
		bool ResolveOutgoingIORStack( const Vector3& direction, IORStack& outStack ) const override
		{ return ResolveOutgoingStack( direction, outStack ); }
		bool SampleSubset(
			unsigned int mask, Scalar xiLobe, const Point2& xiDirection,
			Scalar xiRoulette, bool applyRoulette,
			ContinuationSampleNM& sample ) const override
		{
			return SampleImpl( mask, xiLobe, xiDirection, xiRoulette, applyRoulette, sample );
		}
	};

	bool ValidateRoughDielectricParams( const Crossing& c )
	{
		return RISE::IsFiniteDouble( c.index ) && c.index > Scalar( 0 ) &&
			RISE::IsFiniteDouble( c.ni ) && c.ni > Scalar( 0 ) &&
			RISE::IsFiniteDouble( c.nt ) && c.nt > Scalar( 0 ) &&
			RISE::IsFiniteDouble( c.eta ) && c.eta > Scalar( 0 ) &&
			RISE::IsFiniteDouble( c.ax ) && c.ax > Scalar( 0 ) && c.ax <= Scalar( 1 ) &&
			RISE::IsFiniteDouble( c.ay ) && c.ay > Scalar( 0 ) && c.ay <= Scalar( 1 );
	}
}

const IContinuationClosurePel* RISE::Implementation::CreateRoughDielectricContinuationClosurePel(
	const RoughDielectricSurface& surface,
	const RayIntersectionGeometric& ri, const IORStack& iorStack,
	const ContinuationPathState& pathState )
{
	const Crossing c( surface, ri, &iorStack, Scalar( 0 ) );
	if( !ValidateRoughDielectricParams( c ) ) return 0;
	if( !c.valid ) return CreateNullContinuationClosurePel();

	std::shared_ptr<IORStack> nextStack(
		IORStackSeeding::NewTransmittedStack( iorStack, c.sheet.get(), c.sheetFrom, !c.inside, c.index ) );
	if( c.eta == Scalar( 1 ) ) {
		return new RoughDielectricDeltaPel(
			ri.ptIntersection, Vector3Ops::Normalize( ri.ray.Dir() ), nextStack, pathState );
	}
	return new RoughDielectricPelClosure(
		ri.ptIntersection, ri.ray.Dir(), c.frame, c.geom,
		RoughDielectricEnergy::Model( c.wi, c.ax, c.ay, c.eta ),
		nextStack, pathState );
}

const IContinuationClosureNM* RISE::Implementation::CreateRoughDielectricContinuationClosureNM(
	const RoughDielectricSurface& surface,
	const RayIntersectionGeometric& ri, const IORStack& iorStack,
	const Scalar nm, const ContinuationPathState& pathState )
{
	const Crossing c( surface, ri, &iorStack, nm );
	if( !ValidateRoughDielectricParams( c ) ) return 0;
	if( !c.valid ) return CreateNullContinuationClosureNM();

	std::shared_ptr<IORStack> nextStack(
		IORStackSeeding::NewTransmittedStack( iorStack, c.sheet.get(), c.sheetFrom, !c.inside, c.index ) );
	if( c.eta == Scalar( 1 ) ) {
		return new RoughDielectricDeltaNM(
			ri.ptIntersection, Vector3Ops::Normalize( ri.ray.Dir() ), nextStack, pathState );
	}
	return new RoughDielectricNMClosure(
		ri.ptIntersection, ri.ray.Dir(), c.frame, c.geom,
		RoughDielectricEnergy::Model( c.wi, c.ax, c.ay, c.eta ),
		nextStack, pathState );
}
