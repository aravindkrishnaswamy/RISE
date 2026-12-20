//////////////////////////////////////////////////////////////////////
//
//  MediumTransport.cpp - Implementation of medium transport utilities
//
//  Author: Aravind Krishnaswamy
//  Date of Birth: March 31, 2026
//  Tabs: 4
//  Comments:
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "MediumTransport.h"
#include "../Lights/LightSampler.h"
#include "../Intersection/RayIntersectionGeometric.h"
#include "../Materials/HeterogeneousMedium.h"
#include "../Materials/HomogeneousMedium.h"
#include "../Materials/HenyeyGreensteinPhaseFunction.h"
#include "../Materials/IsotropicPhaseFunction.h"
#include "FiniteMath.h"
#include <typeinfo>

using namespace RISE;
using namespace RISE::MediumTransport;


CollisionPhaseClosure::CollisionPhaseClosure(
	const IMedium& medium,
	const Point3& scatterPoint,
	const Scalar nm,
	const bool spectral,
	const bool requireContinuationCapability
	) :
  m_pPhase( 0 ),
  m_owned( false )
{
	if( requireContinuationCapability )
	{
		if( spectral && IsContinuationPhaseClosureNMPreflightAllowlisted(medium) ) {
			m_pPhase = medium.MakeContinuationPhaseClosureNM(scatterPoint,nm);
			m_owned = m_pPhase != 0;
		} else if( !spectral && IsContinuationPhaseClosurePelPreflightAllowlisted(medium) ) {
			m_pPhase = medium.MakeContinuationPhaseClosurePel(scatterPoint);
			m_owned = m_pPhase != 0;
		}
		return;
	}

	if( medium.IsFireMedium() )
	{
		if( spectral ) {
			m_pPhase = medium.MakePhaseClosure( scatterPoint, nm );
		} else {
			m_pPhase = medium.MakePhaseClosurePel( scatterPoint );
		}
		m_owned = m_pPhase != 0;
		return;
	}

	m_pPhase = medium.GetPhaseFunction();
}

CollisionPhaseClosure::~CollisionPhaseClosure()
{
	if( m_owned && m_pPhase ) {
		m_pPhase->release();
	}
	m_pPhase = 0;
}

bool MediumTransport::IsContinuationPhaseClosureNMPreflightAllowlisted(
	const IMedium& medium
	)
{
	if( typeid( medium ) == typeid( MultichannelHeterogeneousMedium ) ) {
		const MultichannelHeterogeneousMedium* fire =
			dynamic_cast<const MultichannelHeterogeneousMedium*>( &medium );
		return fire && fire->IsValid();
	}
	if( typeid( medium ) != typeid( HomogeneousMedium ) &&
		typeid( medium ) != typeid( HeterogeneousMedium ) ) {
		return false;
	}

	const IPhaseFunction* phase = medium.GetPhaseFunction();
	if( !phase ) return false;
	if( typeid( *phase ) == typeid( IsotropicPhaseFunction ) ) return true;
	if( typeid( *phase ) == typeid( HenyeyGreensteinPhaseFunction ) ) {
		const Scalar g = phase->GetMeanCosine();
		return RISE::IsFiniteDouble( g ) && g > -1.0 && g < 1.0;
	}
	return false;
}


bool MediumTransport::IsContinuationPhaseClosurePelPreflightAllowlisted(
	const IMedium& medium
	)
{
	return IsContinuationPhaseClosureNMPreflightAllowlisted( medium );
}

//
// MediumScatterBSDF
//

MediumScatterBSDF::MediumScatterBSDF(
	const IPhaseFunction* pPhase,
	const Vector3& wo
	) :
m_pPhase( pPhase ),
m_wo( wo )
{
}

RISEPel MediumScatterBSDF::value(
	const Vector3& vLightIn,
	const RayIntersectionGeometric& ri
	) const
{
	// Phase function is isotropic w.r.t. the surface normal —
	// it depends only on the angle between incoming and outgoing
	// directions.  No cosine-weighted hemisphere clamping.
	return m_pPhase->EvaluatePel( vLightIn, m_wo );
}

Scalar MediumScatterBSDF::valueNM(
	const Vector3& vLightIn,
	const RayIntersectionGeometric& ri,
	const Scalar nm
	) const
{
	return m_pPhase->Evaluate( vLightIn, m_wo );
}


//
// MediumScatterMaterial
//

MediumScatterMaterial::MediumScatterMaterial(
	const IPhaseFunction* pPhase,
	const Vector3& wo
	) :
m_pPhase( pPhase ),
m_wo( wo )
{
}

Scalar MediumScatterMaterial::Pdf(
	const Vector3& vToLight,
	const RayIntersectionGeometric& ri,
	const IORStack& ior_stack
	) const
{
	// DL-73 (ruled not a debt, see docs/DEBT_LEDGER.md
	// "DL-73 RULED NOT A DEBT"): this is the RAW, un-guided phase pdf --
	// deliberately NOT combined with any OpenPGL volume-guiding mixture.
	// RayCaster.cpp's volume phase-scatter continuation records this SAME
	// raw value as its MIS-PARTNER density -- `rs2.bsdfMisPdf = phasePdf`
	// since DL-74 split the two roles apart (`rs2.bsdfPdf` now carries the
	// guided mixture the direction was really drawn from, which the
	// optimal-MIS moment estimator needs).  So the two sides of the
	// env-NEE/env-escape MIS pair, and of the area-NEE/emitter-hit pair,
	// feed PowerHeuristic the identical (phasePdf, p_light) pair and sum to
	// exactly 1.  Combining this with the guide pdf would break that
	// partition -- do not do it.  Fire: `PdfProposal` is that same raw
	// (un-guided) density of the retained collision closure's own
	// sampling proposal; for every non-fire phase function it IS `Pdf`.
	return m_pPhase->PdfProposal( vToLight, m_wo );
}

Scalar MediumScatterMaterial::PdfNM(
	const Vector3& vToLight,
	const RayIntersectionGeometric& ri,
	const Scalar nm,
	const IORStack& ior_stack
	) const
{
	return m_pPhase->Pdf( vToLight, m_wo );
}


//
// In-scattering evaluation
//

RISEPel MediumTransport::EvaluateInScattering(
	const Point3& scatterPoint,
	const Vector3& wo,
	const IMedium* pMedium,
	const IPhaseFunction* pPhase,
	const IRayCaster& caster,
	const Implementation::LightSampler* pLightSampler,
	ISampler& sampler,
	const RasterizerState& rast,
	const IObject* pMediumObject,
	Scalar neeTrainingScale,
	const IORStack* pGradedIndexStack,
	const IORStack* pMediumStack
	)
{
	if( !pMedium || !pLightSampler )
	{
		return RISEPel( 0, 0, 0 );
	}

	if( !pPhase )
	{
		return RISEPel( 0, 0, 0 );
	}

	// Create adapter BSDF and material for the phase function
	MediumScatterBSDF scatterBSDF( pPhase, wo );
	MediumScatterMaterial scatterMaterial( pPhase, wo );

	// Construct a synthetic intersection at the scatter point.
	// The "normal" is set to the outgoing direction — this ensures
	// that cosine terms in the light sampler (dot(vToLight, normal))
	// produce the correct geometric factor for isotropic scattering.
	// For phase functions this cosine factor is already accounted
	// for in the phase function evaluation, so we set the normal
	// to the outgoing direction and rely on the phase function value.
	RayIntersectionGeometric scatterRI( Ray( scatterPoint, wo ), rast );
	scatterRI.bHit = true;
	scatterRI.ptIntersection = scatterPoint;
	scatterRI.vNormal = wo;
	scatterRI.onb.CreateFromW( wo );

	// DL-185: `neeTrainingScale` forwards CastRay's LOCAL cast-level RR
	// compensation for THIS call (default 1 for every other caller) --
	// scales the optimal-MIS training integrand only, never the returned
	// in-scattered radiance itself.
	return pLightSampler->EvaluateDirectLighting(
		scatterRI, scatterBSDF, &scatterMaterial,
		caster, sampler, 0, pMedium, true, pMediumObject,
		0, 0, neeTrainingScale,
		/*bBsdfSamplingPartnerExists*/ true, pGradedIndexStack,
		/*bSMSCoversDeltaLights*/ false, pMediumStack );
}

Scalar MediumTransport::EvaluateInScatteringNM(
	const Point3& scatterPoint,
	const Vector3& wo,
	const IMedium* pMedium,
	const IPhaseFunction* pPhase,
	const Scalar nm,
	const IRayCaster& caster,
	const Implementation::LightSampler* pLightSampler,
	ISampler& sampler,
	const RasterizerState& rast,
	const IObject* pMediumObject,
	Scalar neeTrainingScale,
	const IORStack* pGradedIndexStack,
	const IORStack* pMediumStack
	)
{
	if( !pMedium || !pLightSampler )
	{
		return 0;
	}

	if( !pPhase )
	{
		return 0;
	}

	MediumScatterBSDF scatterBSDF( pPhase, wo );
	MediumScatterMaterial scatterMaterial( pPhase, wo );

	RayIntersectionGeometric scatterRI( Ray( scatterPoint, wo ), rast );
	scatterRI.bHit = true;
	scatterRI.ptIntersection = scatterPoint;
	scatterRI.vNormal = wo;
	scatterRI.onb.CreateFromW( wo );

	// DL-185 -- see the RGB twin above.
	return pLightSampler->EvaluateDirectLightingNM(
		scatterRI, scatterBSDF, &scatterMaterial,
		nm, caster, sampler, 0, pMedium, true, pMediumObject,
		0, 0, neeTrainingScale,
		/*bBsdfSamplingPartnerExists*/ true, pGradedIndexStack,
		/*bSMSCoversDeltaLights*/ false, pMediumStack );
}
