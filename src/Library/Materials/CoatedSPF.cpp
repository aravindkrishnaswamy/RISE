//////////////////////////////////////////////////////////////////////
//
//  CoatedSPF.cpp - Mixture importance sampler for `coated_material`.
//    See CoatedSPF.h for the estimator and its three consequences.
//
//  Author: Aravind Krishnaswamy
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "CoatedSPF.h"
#include "CoatedLayer.h"
#include "../Utilities/MicrofacetUtils.h"
#include "../Utilities/GeometricUtilities.h"
#include "../Intersection/RayIntersectionGeometric.h"

using namespace RISE;
using namespace RISE::Implementation;

CoatedSPF::CoatedSPF( const CoatedBRDF& brdf, const ISPF& baseSPF ) :
  pBRDF( &brdf ),
  pBaseSPF( &baseSPF )
{
	pBRDF->addref();
	pBaseSPF->addref();
}

CoatedSPF::~CoatedSPF()
{
	safe_release( pBRDF );
	safe_release( pBaseSPF );
}

namespace
{
	//! Ray-facing shading frame; identical construction to
	//! GGXSPF::Scatter's FlipW and to CoatedBRDF's, so evaluator and
	//! sampler share one frame.
	inline RISE::OrthonormalBasis3D RayFacingONB( const RISE::RayIntersectionGeometric& ri )
	{
		RISE::OrthonormalBasis3D onb = ri.onb;
		if( RISE::Vector3Ops::Dot( ri.ray.Dir(), ri.onb.w() ) > NEARZERO ) {
			onb.FlipW();
		}
		return onb;
	}

	//! Ray-anchored geometric normal for the horizon gate.
	inline RISE::Vector3 GeomNormal( const RISE::RayIntersectionGeometric& ri, const RISE::Vector3& n )
	{
		const RISE::Vector3& raw = ( RISE::Vector3Ops::SquaredModulus( ri.vGeomNormal ) > RISE::Scalar(1e-12) )
			? ri.vGeomNormal : n;
		return ( RISE::Vector3Ops::Dot( raw, ri.ray.Dir() ) < 0 ) ? raw : -raw;
	}
}

Scalar CoatedSPF::PdfImpl(
	const RayIntersectionGeometric& ri,
	const Vector3& woIn,
	const Scalar nm,
	const IORStack& ior_stack
	) const
{
	const OrthonormalBasis3D onb = RayFacingONB( ri );
	const Vector3 n  = onb.w();
	const Vector3 wi = Vector3Ops::Normalize( -ri.ray.Dir() );
	const Vector3 wo = Vector3Ops::Normalize( woIn );

	if( Vector3Ops::Dot( wi, n ) <= 0 ) {
		return 0;
	}

	const Scalar cosWi = Vector3Ops::Dot( wi, n );
	const Scalar cosWo = Vector3Ops::Dot( wo, n );

	CoatedBRDF::CoatParams cp;
	pBRDF->ResolveCoat( ri, nm, cp );
	const Scalar pCoat = cp.weight * CoatedLayer::Fresnel( cosWi, cp.eta );

	if( cosWo < 0 )
	{
		// DL-23 -- TRANSMISSION.  Mirrors FabricSPF::PdfWithParams's
		// identical branch: reached only when the substrate scatters
		// over the full sphere; otherwise this is the committed
		// `cosWo <= 0 -> return 0`, bit for bit, and no substrate call is
		// made.  NO GEOMETRIC-HORIZON GATE -- this IS the below-horizon
		// transport, on FabricSPF's / WeaveSPF's precedent.  The coat
		// lobe contributes NOTHING here (VNDF reflection sampling about
		// the ray-facing normal can never draw a below-horizon
		// direction), so the mixture's transmit arm is `(1-pCoat)*qBase`
		// alone.
		if( !pBRDF->BaseScattersFullSphere() ) {
			return 0;
		}
		const Scalar qBaseT = ( nm < 0 )
			? pBaseSPF->Pdf( ri, wo, ior_stack )
			: pBaseSPF->PdfNM( ri, wo, nm, ior_stack );
		return r_max( Scalar(0), ( Scalar(1) - pCoat ) * qBaseT );
	}

	if( cosWo == 0 ) {
		return 0;
	}

	// Same geometric-horizon rejection the sampler applies, so a
	// direction Scatter can no longer emit carries zero density (MIS
	// consistency -- see GGXSPF::Pdf).
	if( Vector3Ops::Dot( wo, GeomNormal( ri, n ) ) <= 0 ) {
		return 0;
	}

	// DL-192: `VNDF_Pdf_Aniso` reports the density of what the COAT
	// branch's sampler (below, `ScatterImpl`) actually draws -- which
	// samples about `ResolveCoatFrame`'s frame, not the substrate's
	// bare `onb`.  Self-gates to 0 when `wi`/`wo` fall below the
	// perturbed frame's own horizon (its `cosWi < 1e-10` check), so no
	// separate guard is needed here.
	const OrthonormalBasis3D coatOnb = pBRDF->ResolveCoatFrame( ri, onb );
	const Scalar qCoat = MicrofacetUtils::VNDF_Pdf_Aniso( wi, wo, coatOnb, cp.alpha, cp.alpha );
	const Scalar qBaseOuter = ( nm < 0 )
		? pBaseSPF->Pdf( ri, wo, ior_stack )
		: pBaseSPF->PdfNM( ri, wo, nm, ior_stack );

	// DL-388: the substrate branch's refracted-frame half (see ScatterImpl):
	// the base SPF's density at the internal direction wo' that Snell
	// pairs with wo, times the solid-angle Jacobian of the refraction,
	// dw'/dw = cos_o / (eta^2 mu_o')  (from n^2 cos dw being invariant).
	const Scalar omega  = pBRDF->RefractedSampleFraction();
	const Scalar omegaC = pBRDF->RecycledSampleFraction();
	Scalar qBase = qBaseOuter;
	if( omega > Scalar(0) ) {
		const RayIntersectionGeometric riIn = pBRDF->MakeSubstrateRecord( ri, onb, cp );
		const Vector3 woIn = CoatedLayer::RefractIntoCoat( wo, n, cp.eta );
		const Scalar  muIn = Vector3Ops::Dot( woIn, n );
		const Scalar  qIn  = ( nm < 0 )
			? pBaseSPF->Pdf( riIn, woIn, ior_stack )
			: pBaseSPF->PdfNM( riIn, woIn, nm, ior_stack );
		const Scalar qRefr = ( muIn > Scalar(0) ) ? qIn * cosWo / ( cp.eta * cp.eta * muIn ) : Scalar(0);
		// The recycled-term share: a cosine lobe about n (its geometric-
		// horizon rejections make it a sub-density, like the sampler).
		qBase = ( Scalar(1) - omega - omegaC ) * qBaseOuter + omega * qRefr + omegaC * ( cosWo * INV_PI );
	}

	return r_max( Scalar(0), pCoat * qCoat + ( Scalar(1) - pCoat ) * qBase );
}

Scalar CoatedSPF::Pdf(
	const RayIntersectionGeometric& ri,
	const Vector3& wo,
	const IORStack& ior_stack
	) const
{
	return PdfImpl( ri, wo, Scalar(-1), ior_stack );
}

Scalar CoatedSPF::PdfNM(
	const RayIntersectionGeometric& ri,
	const Vector3& wo,
	const Scalar nm,
	const IORStack& ior_stack
	) const
{
	return PdfImpl( ri, wo, nm, ior_stack );
}

void CoatedSPF::ScatterImpl(
	const RayIntersectionGeometric& ri,
	ISampler& sampler,
	const Scalar nm,
	ScatteredRayContainer& scattered,
	const IORStack& ior_stack
	) const
{
	const OrthonormalBasis3D onb = RayFacingONB( ri );
	const Vector3 n     = onb.w();
	const Vector3 geomN = GeomNormal( ri, n );
	const Vector3 wi    = Vector3Ops::Normalize( -ri.ray.Dir() );

	const Scalar cosWi = Vector3Ops::Dot( wi, n );
	if( cosWi <= 0 ) {
		return;
	}

	CoatedBRDF::CoatParams cp;
	pBRDF->ResolveCoat( ri, nm, cp );

	// 7.5's selection weight: coverage x Fresnel.  The complement goes
	// to the substrate branch, where the base SPF distributes it across
	// its own lobes by its own weights.
	const Scalar pCoat = cp.weight * CoatedLayer::Fresnel( cosWi, cp.eta );

	// DL-192: the coat's OWN frame -- ResolveCoatFrame is `onb`
	// unchanged when no coat-normal painter is bound.  `cosWiCoat` is
	// deliberately separate from `cosWi` above (which keeps gating the
	// substrate-branch entry and selection weight, unperturbed): a
	// tilted coat normal can put `wi` below the COAT's own horizon
	// even though it's above the substrate's, in which case the coat
	// branch draws nothing (matching PdfImpl's `VNDF_Pdf_Aniso`, which
	// self-gates on the identical condition) -- an accepted grazing
	// dimming, the same one any normal-mapped BRDF has.
	const OrthonormalBasis3D coatOnb = pBRDF->ResolveCoatFrame( ri, onb );
	const Scalar cosWiCoat = Vector3Ops::Dot( wi, coatOnb.w() );

	const unsigned int before = scattered.Count();
	Vector3 wo;
	ScatteredRay::ScatRayType lobeType = ScatteredRay::eRayReflection;
	bool sampled = false;

	const Scalar uLobe  = sampler.Get1D();
	const Scalar omega  = pBRDF->RefractedSampleFraction();
	const Scalar omegaC = pBRDF->RecycledSampleFraction();
	const Scalar uSub   = ( uLobe - pCoat ) / r_max( Scalar(1e-12), Scalar(1) - pCoat );
	if( uLobe >= pCoat && omegaC > Scalar(0) && uSub >= omega && uSub < omega + omegaC )
	{
		// --- DL-388: the recycled term's technique -- a cosine lobe about
		//     the macro normal (selection again reuses `uLobe`).  M is a
		//     broad field the substrate's own sampler cannot reach once its
		//     lobe is narrow; this caps M's sample weight.  Tagged diffuse:
		//     it is what the recycled light is.
		// Draws hoisted: argument evaluation order is unspecified (Clang L->R, MSVC R->L).
		const Scalar ptrandU = sampler.Get1D();
		const Scalar ptrandV = sampler.Get1D();
		const Point2 ptrand( ptrandU, ptrandV );
		wo = GeometricUtilities::CreateDiffuseVector( onb, ptrand );
		const bool   valid = ( Vector3Ops::Dot( wo, n ) > 0 ) && ( Vector3Ops::Dot( wo, geomN ) > 0 );
		const Scalar q = valid ? PdfImpl( ri, wo, nm, ior_stack ) : Scalar(0);
		if( !valid || q <= Scalar(1e-12) ) {
			return;
		}
		const Scalar cosWo = Vector3Ops::Dot( wo, n );
		ScatteredRay sub;
		sub.type    = ScatteredRay::eRayDiffuse;
		sub.isDelta = false;
		sub.ray.Set( ri.ptIntersection, wo );
		sub.pdf     = q;
		if( nm < 0 ) {
			sub.kray = pBRDF->value( wo, ri ) * ( cosWo / q );
		} else {
			sub.krayNM = pBRDF->valueNM( wo, ri, nm ) * ( cosWo / q );
		}
		scattered.AddScatteredRay( sub );
		return;
	}
	if( uLobe >= pCoat && omega > Scalar(0) &&
	    ( uLobe - pCoat ) < omega * ( Scalar(1) - pCoat ) )
	{
		// --- DL-388: substrate lobe sampled IN THE COAT'S FRAME.  The base
		//     SPF draws an internal direction from the refracted view; it
		//     is refracted out, or -- outside the escape cone -- trapped by
		//     total internal reflection, in which case this draw emits
		//     nothing (PdfImpl reports the matching sub-density).  The
		//     selection reuses `uLobe` (no extra dimension); omega is 0 for
		//     every substrate model but the GGX lobe reservoir, so the
		//     Lambertian / Oren-Nayar / fabric / weave draws are unchanged.
		const RayIntersectionGeometric riIn = pBRDF->MakeSubstrateRecord( ri, onb, cp );
		ScatteredRayContainer inner;
		if( nm < 0 ) {
			pBaseSPF->Scatter( riIn, sampler, inner, ior_stack );
		} else {
			pBaseSPF->ScatterNM( riIn, sampler, nm, inner, ior_stack );
		}
		if( inner.Count() == 0 || inner[0].isDelta ) {
			return;
		}
		Scalar cosOut = 0;
		if( !CoatedLayer::RefractOutOfCoat( Vector3Ops::Normalize( inner[0].ray.Dir() ), n, cp.eta, wo, cosOut ) ) {
			return;
		}
		const bool   valid = ( Vector3Ops::Dot( wo, n ) > 0 ) && ( Vector3Ops::Dot( wo, geomN ) > 0 );
		const Scalar q = valid ? PdfImpl( ri, wo, nm, ior_stack ) : Scalar(0);
		if( !valid || q <= Scalar(1e-12) ) {
			return;
		}
		const Scalar cosWo = Vector3Ops::Dot( wo, n );
		ScatteredRay sub;
		sub.type    = inner[0].type;
		sub.isDelta = false;
		sub.ray.Set( ri.ptIntersection, wo );
		sub.pdf     = q;
		if( nm < 0 ) {
			sub.kray = pBRDF->value( wo, ri ) * ( cosWo / q );
		} else {
			sub.krayNM = pBRDF->valueNM( wo, ri, nm ) * ( cosWo / q );
		}
		scattered.AddScatteredRay( sub );
		return;
	}

	if( uLobe < pCoat )
	{
		// --- coat lobe: anisotropic-capable VNDF sampling at the
		//     isotropic coat alpha (7.2 gives the coat one roughness).
		//     u1/u2 are drawn UNCONDITIONALLY (HasFixedDimensionBudget)
		//     even when `cosWiCoat <= 0` rejects the draw below.
		const Scalar u1 = sampler.Get1D();
		const Scalar u2 = sampler.Get1D();
		const Vector3 m = MicrofacetUtils::VNDF_Sample_Aniso( wi, coatOnb, cp.alpha, cp.alpha, u1, u2 );
		const Scalar wiDotM = Vector3Ops::Dot( wi, m );
		if( cosWiCoat > 0 && wiDotM > 0 ) {
			wo = Vector3Ops::Normalize( m * ( Scalar(2) * wiDotM ) - wi );
			// eRayReflection is the honest tag for a coat lobe, and
			// every modern integrator reads it correctly.
			//
			// KNOWN, NOT FIXED: FinalGatherShaderOp
			// (FinalGatherShaderOp.cpp:663) picks its continuation with
			// RandomlySelectDiffuse, so under that legacy shader-op the
			// coat branch's samples are DROPPED and the gather sees a
			// substrate-only response.  That is a pre-existing property
			// of the op -- it does the same to GGX's and Polished's
			// specular lobes -- and fixing it means changing the op's
			// selection policy, which is out of scope here and would
			// move every existing final-gather render.  Recorded so the
			// next reader does not rediscover it as a coated bug.
			lobeType = ScatteredRay::eRayReflection;
			sampled = true;
		}
	}
	else
	{
		// --- substrate branch: the base SPF chooses the direction (and
		//     the lobe tag, which downstream heuristics read).  It
		//     writes straight into the caller's container so any IOR-
		//     stack state it attaches is preserved; its `kray` and
		//     `pdf` are OVERWRITTEN below with the layered values.
		//
		//     Every material on CoatedMaterial's substrate allowlist
		//     (Lambertian, Oren-Nayar, GGX) emits AT MOST ONE ray per
		//     Scatter call -- the allowlist is what makes the
		//     single-sample estimator below well-posed.  The loop still
		//     rewrites every ray the base added so no stale base-weight
		//     ray can escape if that ever changes.
		// CLOSED LAYER -- no debt-30 eta^2 factor here, and none owed.
		// The coat is entered and left in the SAME medium, so the ray this
		// SPF hands back carries no net stack change and
		// RISE::RadianceEtaScale returns exactly 1 at whatever radiance-mode
		// consumer reads it.  The coat's own exit-side radiance compression
		// is already inside the layered BRDF as the 1/eta^2 of
		// CoatedLayer.h's closed form (Mitsuba plastic's m_invEta2) -- adding
		// the consumer-side factor on top would double it.
		if( nm < 0 ) {
			pBaseSPF->Scatter( ri, sampler, scattered, ior_stack );
		} else {
			pBaseSPF->ScatterNM( ri, sampler, nm, scattered, ior_stack );
		}
		if( scattered.Count() > before ) {
			wo = Vector3Ops::Normalize( scattered[before].ray.Dir() );
			lobeType = scattered[before].type;
			sampled = true;
		}
	}

	if( !sampled ) {
		// The substrate branch may have left rejected rays behind; it
		// only reaches here having added none.
		return;
	}

	if( scattered.Count() > before )
	{
		// Substrate branch: reprice EACH ray the base added against the
		// full mixture.  DL-23: a `transmission thin` weave/fabric
		// substrate can emit either a CONTINUUM below-horizon ray or a
		// DELTA gap ray here (WeaveSPF.cpp), and the two need different
		// treatment -- a delta direction's `PdfImpl` would report the
		// CONTINUUM mixture density at that point, not the Dirac the ray
		// actually carries, so this no longer shares one cached density
		// with the coat branch below (FabricSPF.cpp's identical
		// restructuring, R8 P1.1).
		for( unsigned int i = before; i < scattered.Count(); ++i )
		{
			ScatteredRay& s = scattered[i];
			const Vector3 sw   = Vector3Ops::Normalize( s.ray.Dir() );
			const Scalar  scos = Vector3Ops::Dot( sw, n );

			if( s.isDelta )
			{
				// A delta lobe from the substrate -- today, exactly a
				// `transmission thin` weave's gap pass-through.
				// `isDelta` and the substrate's own `pdf` MARKER (not a
				// density) are left untouched, so PT/BDPT/VCM keep
				// routing this sample around the density (ISPF.h)
				// instead of dividing by a Dirac; only `kray` is
				// repriced, by the coat's BARE (non-recycled)
				// two-crossing attenuation and this wrapper's OWN
				// substrate-branch selection probability `(1-pCoat)` --
				// mirrors FabricSPF::ScatterImpl's identical delta
				// branch verbatim, substituting `CoatedLayer::Fresnel`/
				// `PassTransmittance` for `FabricBRDF::SheenTransmit`.
				// NO `rec` (recycling) factor: that denominator is the
				// multi-bounce series between the coat and the
				// substrate SURFACE, which a measure-zero direction has
				// zero probability of receiving.
				if( !pBRDF->BaseScattersFullSphere() || cosWi <= 0 || scos >= 0 ) {
					s.kray   = RISEPel( 0, 0, 0 );
					s.krayNM = 0;
					continue;
				}
				const Scalar muDelta = -scos;
				const Scalar Tin  = Scalar(1) - CoatedLayer::Fresnel( cosWi,   cp.eta );
				const Scalar Tout = Scalar(1) - CoatedLayer::Fresnel( muDelta, cp.eta );
				const Scalar sel  = r_max( Scalar(1e-12), Scalar(1) - pCoat );
				if( nm < 0 ) {
					const RISEPel Ain   = CoatedLayer::PassTransmittanceRGB( cosWi,   cp.eta, cp.thickness, cp.absorption, cp.tint, cp.tinted );
					const RISEPel Aout  = CoatedLayer::PassTransmittanceRGB( muDelta, cp.eta, cp.thickness, cp.absorption, cp.tint, cp.tinted );
					const RISEPel atten = Ain * Aout * ( Tin * Tout / ( cp.eta * cp.eta ) );
					s.kray = s.kray * ( atten / sel );
				} else {
					const Scalar Ain   = CoatedLayer::PassTransmittance( cosWi,   cp.eta, cp.thickness, cp.absorption, cp.tint[0], cp.tinted );
					const Scalar Aout  = CoatedLayer::PassTransmittance( muDelta, cp.eta, cp.thickness, cp.absorption, cp.tint[0], cp.tinted );
					const Scalar atten = Ain * Aout * ( Tin * Tout / ( cp.eta * cp.eta ) );
					s.krayNM = s.krayNM * ( atten / sel );
				}
				continue;
			}

			const bool sValid = ( scos > 0 && Vector3Ops::Dot( sw, geomN ) > 0 )
			                 || ( scos < 0 && pBRDF->BaseScattersFullSphere() );
			const Scalar sq = sValid ? PdfImpl( ri, sw, nm, ior_stack ) : Scalar(0);

			if( !sValid || sq <= Scalar(1e-12) ) {
				// Same reasoning as the delta branch's guard: kill the
				// throughput, keep the base's density.
				//
				// Unreachable for the pre-DL-23 allowlisted substrates
				// (Lambertian, Oren-Nayar, GGX): all three gate their
				// own samples against the shading hemisphere AND the
				// same ray-anchored geometric horizon this function
				// uses, so a direction that survives their gate
				// survives this one.  Kept as a guard against a future
				// substrate with a looser gate.
				s.kray = RISEPel( 0, 0, 0 );
				s.krayNM = 0;
				continue;
			}

			// `|cos|`, not `cos`: a transmit-side draw is below the
			// shading normal and its projected-solid-angle weight is
			// the magnitude.  Identical to the committed `scos`
			// wherever `scos > 0`, which is everywhere a
			// reflection-only substrate can land.
			const Scalar absCos = ( scos < 0 ) ? -scos : scos;
			if( nm < 0 ) {
				s.kray = pBRDF->value( sw, ri ) * ( absCos / sq );
			} else {
				s.krayNM = pBRDF->valueNM( sw, ri, nm ) * ( absCos / sq );
			}
			s.pdf     = sq;
			s.isDelta = false;
		}
	}
	else
	{
		// Coat branch: build the ray.  Always a reflection (VNDF
		// sampling about the ray-facing normal can never draw a
		// below-horizon direction), so this is untouched by DL-23.
		const Scalar cosWo = Vector3Ops::Dot( wo, n );
		const bool   valid = ( cosWo > 0 ) && ( Vector3Ops::Dot( wo, geomN ) > 0 );
		const Scalar q = valid ? PdfImpl( ri, wo, nm, ior_stack ) : Scalar(0);
		if( !valid || q <= Scalar(1e-12) ) {
			// No ray was ever added for the coat branch; nothing to zero.
			return;
		}

		ScatteredRay coat;
		coat.type    = lobeType;
		coat.isDelta = false;
		coat.ray.Set( ri.ptIntersection, wo );
		coat.pdf     = q;
		if( nm < 0 ) {
			coat.kray = pBRDF->value( wo, ri ) * ( cosWo / q );
		} else {
			coat.krayNM = pBRDF->valueNM( wo, ri, nm ) * ( cosWo / q );
		}
		scattered.AddScatteredRay( coat );
	}
}

// DL-05.  Mirrors ScatterImpl's substrate-branch delta re-pricing step
// for step: the ray-facing `cosWi <= 0` early-out; the substrate branch
// taken with probability `1 - pCoat`; the delta ray kept only when the
// base scatters over the full sphere (its direction is the incoming one,
// so `scos = -cosWi < 0` always and `muDelta = cosWi`); its kray scaled
// by the coat's bare two-crossing attenuation over `sel`.  The
// expectation multiplies back by the branch probability -- written
// literally, not simplified, so it stays the Scatter-side number.
RISEPel CoatedSPF::DeltaPassThroughTransmittance(
	const RayIntersectionGeometric& ri
	) const
{
	const OrthonormalBasis3D onb = RayFacingONB( ri );
	const Vector3 wi    = Vector3Ops::Normalize( -ri.ray.Dir() );
	const Scalar  cosWi = Vector3Ops::Dot( wi, onb.w() );
	if( cosWi <= 0 || !pBRDF->BaseScattersFullSphere() ) {
		return RISEPel( 0, 0, 0 );
	}
	const RISEPel baseT = pBaseSPF->DeltaPassThroughTransmittance( ri );
	if( !( ColorMath::MaxValue( baseT ) > 0 ) ) {
		return RISEPel( 0, 0, 0 );
	}

	CoatedBRDF::CoatParams cp;
	pBRDF->ResolveCoat( ri, Scalar(-1), cp );
	const Scalar pCoat   = cp.weight * CoatedLayer::Fresnel( cosWi, cp.eta );
	const Scalar muDelta = cosWi;
	const Scalar Tin  = Scalar(1) - CoatedLayer::Fresnel( cosWi,   cp.eta );
	const Scalar Tout = Scalar(1) - CoatedLayer::Fresnel( muDelta, cp.eta );
	const Scalar sel  = r_max( Scalar(1e-12), Scalar(1) - pCoat );
	const RISEPel Ain   = CoatedLayer::PassTransmittanceRGB( cosWi,   cp.eta, cp.thickness, cp.absorption, cp.tint, cp.tinted );
	const RISEPel Aout  = CoatedLayer::PassTransmittanceRGB( muDelta, cp.eta, cp.thickness, cp.absorption, cp.tint, cp.tinted );
	const RISEPel atten = Ain * Aout * ( Tin * Tout / ( cp.eta * cp.eta ) );
	return baseT * atten * ( ( Scalar(1) - pCoat ) / sel );
}

Scalar CoatedSPF::DeltaPassThroughTransmittanceNM(
	const RayIntersectionGeometric& ri,
	const Scalar nm
	) const
{
	const OrthonormalBasis3D onb = RayFacingONB( ri );
	const Vector3 wi    = Vector3Ops::Normalize( -ri.ray.Dir() );
	const Scalar  cosWi = Vector3Ops::Dot( wi, onb.w() );
	if( cosWi <= 0 || !pBRDF->BaseScattersFullSphere() ) {
		return 0;
	}
	const Scalar baseT = pBaseSPF->DeltaPassThroughTransmittanceNM( ri, nm );
	if( !( baseT > 0 ) ) {
		return 0;
	}

	CoatedBRDF::CoatParams cp;
	pBRDF->ResolveCoat( ri, nm, cp );
	const Scalar pCoat   = cp.weight * CoatedLayer::Fresnel( cosWi, cp.eta );
	const Scalar muDelta = cosWi;
	const Scalar Tin  = Scalar(1) - CoatedLayer::Fresnel( cosWi,   cp.eta );
	const Scalar Tout = Scalar(1) - CoatedLayer::Fresnel( muDelta, cp.eta );
	const Scalar sel  = r_max( Scalar(1e-12), Scalar(1) - pCoat );
	// `cp.tint[0]` -- the exact expression ScatterImpl's NM delta branch
	// uses (ResolveCoat's NM regime stores the wavelength's tint there).
	const Scalar Ain   = CoatedLayer::PassTransmittance( cosWi,   cp.eta, cp.thickness, cp.absorption, cp.tint[0], cp.tinted );
	const Scalar Aout  = CoatedLayer::PassTransmittance( muDelta, cp.eta, cp.thickness, cp.absorption, cp.tint[0], cp.tinted );
	const Scalar atten = Ain * Aout * ( Tin * Tout / ( cp.eta * cp.eta ) );
	return baseT * atten * ( ( Scalar(1) - pCoat ) / sel );
}

// DL-329.  ScatterImpl's substrate-branch delta re-pricing, for ONE
// known ray at the companion wavelength `nm`: the base answers its own
// companion kray (a weave's gap: 1), the coat multiplies its bare
// two-crossing attenuation at `nm` (`cp.tint[0]` is the wavelength's
// tint in the NM regime, as in ScatterImpl) and divides by `1 - pCoat`.
Scalar CoatedSPF::EvaluateKrayNM(
	const RayIntersectionGeometric& ri,
	const Vector3& outDir,
	ScatteredRay::ScatRayType rayType,
	Scalar nm,
	const IORStack& ior_stack
	) const
{
	// The coat lobe is eRayReflection and the base's continuum rays keep
	// their own non-refraction types: only a substrate delta ray is here.
	if( rayType != ScatteredRay::eRayRefraction ) {
		return -1;
	}
	const OrthonormalBasis3D onb = RayFacingONB( ri );
	const Vector3 n     = onb.w();
	const Vector3 wi    = Vector3Ops::Normalize( -ri.ray.Dir() );
	const Scalar  cosWi = Vector3Ops::Dot( wi, n );
	if( cosWi <= 0 ) {
		return -1;
	}
	const Scalar baseK = pBaseSPF->EvaluateKrayNM( ri, outDir, rayType, nm, ior_stack );
	if( baseK < 0 ) {
		return -1;
	}
	const Scalar scos = Vector3Ops::Dot( Vector3Ops::Normalize( outDir ), n );
	if( !pBRDF->BaseScattersFullSphere() || scos >= 0 ) {
		return 0;		// ScatterImpl zeroes this ray's kray
	}

	CoatedBRDF::CoatParams cp;
	pBRDF->ResolveCoat( ri, nm, cp );
	const Scalar pCoat   = cp.weight * CoatedLayer::Fresnel( cosWi, cp.eta );
	const Scalar muDelta = -scos;
	const Scalar Tin  = Scalar(1) - CoatedLayer::Fresnel( cosWi,   cp.eta );
	const Scalar Tout = Scalar(1) - CoatedLayer::Fresnel( muDelta, cp.eta );
	const Scalar sel  = r_max( Scalar(1e-12), Scalar(1) - pCoat );
	const Scalar Ain  = CoatedLayer::PassTransmittance( cosWi,   cp.eta, cp.thickness, cp.absorption, cp.tint[0], cp.tinted );
	const Scalar Aout = CoatedLayer::PassTransmittance( muDelta, cp.eta, cp.thickness, cp.absorption, cp.tint[0], cp.tinted );
	const Scalar atten = Ain * Aout * ( Tin * Tout / ( cp.eta * cp.eta ) );
	return baseK * ( atten / sel );
}

void CoatedSPF::Scatter(
	const RayIntersectionGeometric& ri,
	ISampler& sampler,
	ScatteredRayContainer& scattered,
	const IORStack& ior_stack
	) const
{
	ScatterImpl( ri, sampler, Scalar(-1), scattered, ior_stack );
}

void CoatedSPF::ScatterNM(
	const RayIntersectionGeometric& ri,
	ISampler& sampler,
	const Scalar nm,
	ScatteredRayContainer& scattered,
	const IORStack& ior_stack
	) const
{
	ScatterImpl( ri, sampler, nm, scattered, ior_stack );
}

// DELIBERATELY NO EvaluateKrayNM OVERRIDE FOR CONTINUUM RAYS (the
// DL-329 override below answers ONLY for a substrate delta ray).
//
// An earlier revision of this file had one.  It computed
// `valueNM(nm) * cos / PdfImpl(nm)` -- but `PdfImpl(nm)` is the
// mixture density at the COMPANION wavelength, while the ray it is
// being asked about was drawn from the density at the HERO wavelength.
// Those two coincide only when every coat and substrate painter is
// wavelength-independent; the moment one is not (a dispersive
// `coat_ior`, a spectral substrate reflectance) the estimator divides
// by the wrong density, which is a BIAS rather than an approximation.
//
// Falling through to the ISPF default (-1) is strictly better: it
// routes PathTracingIntegrator to `valueNM * cos / pS->pdf`, and
// `pS->pdf` is the density stored ON the sampled ray -- the true hero
// mixture pdf that actually drew it.  Since `Scatter` writes exactly
// that value and `value`/`valueNM` are the same closed form the
// integrator re-evaluates, the default path is exact.
//
// The criterion is the emitted ray's density AND response: an
// aggregate BSDF divided by a per-lobe conditional density can require
// selected-lobe evaluation even when IBSDF represents every lobe
// (DL-125). Response absent from IBSDF also requires an override.
// CoatedSPF instead emits the aggregate hero mixture density and its
// response matches the aggregate BSDF, so its fallback is appropriate;
// an override using the companion density would change the estimator.
