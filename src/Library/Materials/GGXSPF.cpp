//////////////////////////////////////////////////////////////////////
//
//  GGXSPF.cpp - GGX microfacet SPF implementation.
//
//  Uses a three-lobe mixture model identical in structure to
//  CookTorranceSPF, but with anisotropic VNDF sampling and
//  height-correlated Smith G2.
//
//  Specular lobe weight derivation (with height-correlated G2):
//    BRDF_spec = D * G2 / (4 * cosWi * cosWo)
//    VNDF PDF  = D_v(m) / (4 * woH)
//    D_v(m)    = G1(wi) * wiH * D / cosWi
//    kray      = BRDF_spec * cosWo / pdf
//            = [D * G2 / (4*cosWi*cosWo)] * cosWo * [4*woH / (G1wi*wiH*D/cosWi)]
//            = G2 * woH * cosWi / (cosWi * G1wi * wiH)
//            = G2 / G1wi              (since wiH = woH for reflection)
//
//  Author: Aravind Krishnaswamy
//  Date of Birth: April 6, 2026
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "GGXSPF.h"
#include "../Utilities/GeometricUtilities.h"
#include "../Utilities/Optics.h"
#include "../Utilities/MicrofacetUtils.h"
#include "../Utilities/MicrofacetEnergyLUT.h"
#include "../Utilities/ThinFilm.h"
#include "../Interfaces/ILog.h"

using namespace RISE;
using namespace RISE::Implementation;

GGXSPF::GGXSPF(
	const IPainter& diffuse,
	const IPainter& specular,
	const IScalarPainter& alphaX,
	const IScalarPainter& alphaY,
	const IScalarPainter& ior,
	const IScalarPainter& ext,
	const FresnelMode fresnel_mode,
	const IPainter* tangent_rotation,
	const IScalarPainter* film_ior,
	const IScalarPainter* film_extinction,
	const IScalarPainter* film_thickness,
	const IScalarPainter* tangent_rotation_scalar
	) :
  pDiffuse( &diffuse ),
  pSpecular( &specular ),
  pAlphaX( &alphaX ),
  pAlphaY( &alphaY ),
  pIOR( &ior ),
  pExtinction( &ext ),
  fresnelMode( fresnel_mode ),
  pTangentRotation( tangent_rotation ),
  pTangentRotationScalar( tangent_rotation_scalar ),
  pFilmIOR( film_ior ),
  pFilmExtinction( film_extinction ),
  pFilmThickness( film_thickness )
{
	pDiffuse->addref();
	pSpecular->addref();
	pAlphaX->addref();
	pAlphaY->addref();
	pIOR->addref();
	pExtinction->addref();
	if( pTangentRotation ) pTangentRotation->addref();
	if( pTangentRotationScalar ) pTangentRotationScalar->addref();
	if( pFilmIOR )        pFilmIOR->addref();
	if( pFilmExtinction ) pFilmExtinction->addref();
	if( pFilmThickness )  pFilmThickness->addref();
}

namespace
{
	// Closed-form Schlick hemispherical Fresnel average: F0 + (1-F0)/21.
	template< class T >
	inline T SchlickFresnelAvg( const T& F0 )
	{
		return F0 + (T(1.0) - F0) * (1.0 / 21.0);
	}

	// Landing 8: rotate the tangent ONB per anisotropy_rotation
	// (mirrors GGXBRDF.cpp's helper).  Returns source unchanged when
	// neither rotation input is bound — every pre-L8 GGXSPF site falls
	// back here.  DL-16: `pRotationScalar` (the Scalar-pipe alias) is
	// preferred over `pRotation` (the legacy Color-pipe binding) when
	// both are non-null.
	inline RISE::OrthonormalBasis3D ApplyTangentRotation(
		const RISE::OrthonormalBasis3D& source,
		const RISE::IPainter* pRotation,
		const RISE::IScalarPainter* pRotationScalar,
		const RISE::RayIntersectionGeometric& ri )
	{
		if( pRotationScalar ) {
			const RISE::Scalar angle = pRotationScalar->GetValuesAt( ri ).v[0];
			return RISE::MicrofacetUtils::RotateTangent( source, angle );
		}
		if( !pRotation ) return source;
		const RISE::Scalar angle = RISE::ColorMath::MaxValue( pRotation->GetColor( ri ) );
		return RISE::MicrofacetUtils::RotateTangent( source, angle );
	}
}

GGXSPF::~GGXSPF()
{
	safe_release( pDiffuse );
	safe_release( pSpecular );
	safe_release( pAlphaX );
	safe_release( pAlphaY );
	safe_release( pIOR );
	safe_release( pExtinction );
	if( pTangentRotation ) pTangentRotation->release();
	if( pTangentRotationScalar ) pTangentRotationScalar->release();
	if( pFilmIOR )        pFilmIOR->release();
	if( pFilmExtinction ) pFilmExtinction->release();
	if( pFilmThickness )  pFilmThickness->release();
}

void GGXSPF::SetDiffuse( const IPainter& v )         { v.addref(); safe_release( pDiffuse );    pDiffuse    = &v; }
void GGXSPF::SetSpecular( const IPainter& v )        { v.addref(); safe_release( pSpecular );   pSpecular   = &v; }
void GGXSPF::SetAlphaX( const IScalarPainter& v )    { v.addref(); safe_release( pAlphaX );     pAlphaX     = &v; }
void GGXSPF::SetAlphaY( const IScalarPainter& v )    { v.addref(); safe_release( pAlphaY );     pAlphaY     = &v; }
void GGXSPF::SetIOR( const IScalarPainter& v )       { v.addref(); safe_release( pIOR );        pIOR        = &v; }
void GGXSPF::SetExtinction( const IScalarPainter& v ){ v.addref(); safe_release( pExtinction ); pExtinction = &v; }

// Thin-film FILM slots — mirror of GGXBRDF.cpp.  safe_release is
// null-safe (handles the previously-null film_extinction), addref
// precedes release to survive a self-rebind.
void GGXSPF::SetFilmIOR( const IScalarPainter& v )        { v.addref(); safe_release( pFilmIOR );        pFilmIOR        = &v; }
void GGXSPF::SetFilmExtinction( const IScalarPainter& v ) { v.addref(); safe_release( pFilmExtinction ); pFilmExtinction = &v; }
void GGXSPF::SetFilmThickness( const IScalarPainter& v )  { v.addref(); safe_release( pFilmThickness );  pFilmThickness  = &v; }

void GGXSPF::Scatter(
	const RayIntersectionGeometric& ri,
	ISampler& sampler,
	ScatteredRayContainer& scattered,
	const IORStack& ior_stack
	) const
{
	OrthonormalBasis3D myonb = ri.onb;

	// Ensure normal faces the incoming ray
	if( Vector3Ops::Dot(ri.ray.Dir(), ri.onb.w()) > NEARZERO ) {
		myonb.FlipW();
	}

	// Landing 8: apply the anisotropy_rotation AFTER the FlipW so the
	// rotation is in the (possibly flipped) surface tangent plane.
	myonb = ApplyTangentRotation( myonb, pTangentRotation, pTangentRotationScalar, ri );

	const Vector3 n = myonb.w();
	const Vector3 wi = Vector3Ops::Normalize( -(ri.ray.Dir()) );

	// Geometric-horizon gate: GlintModifier can tilt the shading normal up
	// to 60 deg off the true surface, so a wo that validates against the
	// (tilted) shading normal can still point below the geometric surface --
	// the continuation ray then tunnels into the solid.  Orient the
	// geometric normal to the shading-normal side once here and gate every
	// lobe's sample against it below.  Degenerate vGeomNormal (SquaredModulus
	// guard, matches GlintModifier.cpp) falls back to the shading normal,
	// making the gate a no-op.
	// (ray-anchor sweep: geomN's orientation is anchored to ri.ray.Dir(), not to the shading normal, so a glint tilt cannot flip the gate to the wrong side.)
	const Vector3& geomNRaw = ( Vector3Ops::SquaredModulus( ri.vGeomNormal ) > Scalar(1e-12) )
		? ri.vGeomNormal : n;
	const Vector3 geomN = ( Vector3Ops::Dot( geomNRaw, ri.ray.Dir() ) < 0 ) ? geomNRaw : -geomNRaw;

	Scalar alphaX = r_max( pAlphaX->GetValuesAt(ri).v[0], Scalar(1e-4) );
	Scalar alphaY = r_max( pAlphaY->GetValuesAt(ri).v[0], Scalar(1e-4) );

	// Glossy filtering: increase effective roughness
	if( ri.glossyFilterWidth > 0 ) {
		alphaX = r_min( alphaX + ri.glossyFilterWidth, Scalar(1.0) );
		alphaY = r_min( alphaY + ri.glossyFilterWidth, Scalar(1.0) );
	}

	// Effective alpha, used only for the specular/MS-lobe activation gates
	// below ("is this surface smooth enough that the specular lobe
	// degenerates to a delta?") -- NOT for Kulla-Conty compensation
	// lookups, which take alphaX,alphaY directly since DL-77 (see below).
	const Scalar alphaEff = sqrt( alphaX * alphaY );

	// 3-lobe mixture weights: diffuse + specular + multiscatter.
	// DL-64 / P2-1 (2026-09-13): the specular/MS lobe-selection weight
	// `ws` must stay reachable at F0=0 -- but only eFresnelSchlickF0 has
	// that failure mode (raw F0 can be exactly 0 while the Schlick
	// grazing term (1-cosTheta)^5 is not).  eFresnelConductor and
	// eFresnelThinFilmConductor already multiply a real physically
	// computed Fresnel term by the painter TINT elsewhere (`specColor`);
	// tint==0 legitimately means "no specular energy" there, so the raw
	// tint is already a valid, cheap, always-correct selection weight for
	// those two modes, and for eFresnelConstant (where the raw tint IS its
	// hemispherical mean).  Calling interfaceFresnel.Mean()/MeanNM()
	// unconditionally on EVERY Scatter()/Pdf() call was measured to cost
	// an unconditional 21-tap MicrofacetEnergyLUT::ComputeFresnelAvg
	// (conductor -- the parser DEFAULT) or a 21-node Gauss-Legendre
	// quadrature over a 32-wavelength-step Airy thin-film evaluation
	// (thin-film) -- see docs/DEBT_LEDGER.md
	// "Cost".  Restrict the hemispherical-average path to Schlick mode
	// only; the other modes keep the pre-DL-64 raw-tint weight, which
	// was never the defect.
	const GGXInterfaceFresnel interfaceFresnel { ri, fresnelMode, *pSpecular, *pIOR, *pExtinction, pFilmIOR, pFilmExtinction, pFilmThickness };
	const Scalar wd = ColorMath::MaxValue( ReflectanceColor( *pDiffuse, ri ) );
	const Scalar ws = (fresnelMode == eFresnelSchlickF0)
		? ColorMath::MaxValue( interfaceFresnel.Mean() )
		: ColorMath::MaxValue( ReflectanceColor( *pSpecular, ri ) );
	// DL-63: every LookupEavg/LookupEss/MSLobeZ/MSPdf/SampleMSCosTheta
	// call in this file uses the "G2" (height-correlated) LUT variant,
	// matching the Smith height-correlated G2 masking-shadowing GGXBRDF
	// actually renders with (MicrofacetUtils::GGX_G2_Aniso) -- NOT the
	// separable-G1(wi)*G1(wo) LUT CookTorranceSPF/BRDF use, which is
	// calibrated to a different single-scatter model.  See
	// docs/DEBT_LEDGER.md and the DL-63 ledger row.
	// DL-77 (fixed): the G2 LUT's plain alphaEff=sqrt(alphaX*alphaY) form
	// is calibrated to the ISOTROPIC Smith model -- exact only when
	// alphaX==alphaY.  The "Aniso" twins below resolve an additional
	// anisotropy-ratio table dimension and fall back to the exact
	// isotropic lookup when alphaX==alphaY; see the DL-77 ledger row and
	// docs/DEBT_LEDGER.md "DL-77".
	const Scalar Eavg = MicrofacetEnergyLUT::LookupEavgG2Aniso( alphaX, alphaY );
	// H6: direction-aware MS selection weight -- the true MS albedo for
	// THIS incident direction is F_ms*(1-Ess(cosWi)), not the
	// hemisphere-averaged F_ms*(1-Eavg); using the averaged form let a
	// grazing cosWi on a smooth surface produce a huge, rare kray (see
	// docs/... H6).  Eavg itself is still used unchanged below in the
	// MS lobe's BRDF-value term.
	const Scalar cosWi = Vector3Ops::Dot( wi, n );
	// DL-77 P2 (per-azimuth energy term): Ess_i feeds both this selection
	// weight AND the MS lobe's actual BRDF-value energy term below (kray),
	// so it uses the per-direction LookupEssG2AnisoDirectional (wi's local
	// x,y in the SAME tangent frame alphaX/alphaY are defined in) rather
	// than the azimuth-averaged LookupEssG2Aniso -- see that function's
	// doc comment in MicrofacetEnergyLUT.h for why the H6 sampler shape
	// (MSLobeZG2Aniso/SampleMSCosThetaG2Aniso/MSPdfG2Aniso just below)
	// keeps the averaged lookup instead.
	const Scalar wiLocalX = Vector3Ops::Dot( wi, myonb.u() );
	const Scalar wiLocalY = Vector3Ops::Dot( wi, myonb.v() );
	const Scalar Ess_i = MicrofacetEnergyLUT::LookupEssG2AnisoDirectional( cosWi, wiLocalX, wiLocalY, alphaX, alphaY );
	const Scalar wms = ws * (1.0 - Ess_i);
	const Scalar total = wd + ws + wms;
	// Exact MS-lobe outgoing-direction normalization, shared by every
	// mixPdf site below and by the MS lobe's own sampler/kray.
	const Scalar msZ = MicrofacetEnergyLUT::MSLobeZG2Aniso( alphaX, alphaY );

	const Scalar pDiffuseSelect = (total > 1e-10) ? wd / total : 1.0;
	const Scalar pSpecSelect    = (total > 1e-10) ? ws / total : 0.0;

	// Randomly select one lobe
	const Scalar uLobe = sampler.Get1D();

	if( uLobe < pDiffuseSelect )
	{
		// --- Diffuse lobe: cosine hemisphere sampling ---
		// Draws hoisted: argument evaluation order is unspecified (Clang L->R, MSVC R->L).
		const Scalar ptrandU = sampler.Get1D();
		const Scalar ptrandV = sampler.Get1D();
		const Point2 ptrand( ptrandU, ptrandV );
		const Vector3 wo = GeometricUtilities::CreateDiffuseVector( myonb, ptrand );
		const Scalar cosTheta = Vector3Ops::Dot( wo, n );

		if( cosTheta > 0 && Vector3Ops::Dot( wo, geomN ) > 0 )
		{
			const Scalar diffPdf = cosTheta * INV_PI;
			const Scalar specPdf = (alphaEff >= 1e-6) ?
				MicrofacetUtils::VNDF_Pdf_Aniso( wi, wo, myonb, alphaX, alphaY ) : 0;
			const Scalar msPdfHere = MicrofacetEnergyLUT::MSPdfG2Aniso( cosTheta, alphaX, alphaY, msZ );
			const Scalar mixPdf = (total > 1e-10) ?
				(wd * diffPdf + wms * msPdfHere + ws * specPdf) / total : diffPdf;

			// `interfaceFresnel` is the same instance computed above for
			// the wsSel weight (DL-64) -- reused here for the diffuse
			// entry/exit transmission (DL-37), unchanged formula.
			const RISEPel kray = ReflectanceColor( *pDiffuse, ri ) * (1.0 / pDiffuseSelect) *
				GGXInterfaceFresnel::Transmission( interfaceFresnel.Directional(cosWi), interfaceFresnel.Directional(cosTheta) );

			ScatteredRay diffuse;
			diffuse.type = ScatteredRay::eRayDiffuse;
			diffuse.ray.Set( ri.ptIntersection, wo );
			diffuse.kray = kray;
			diffuse.pdf = mixPdf;
			diffuse.isDelta = false;
			scattered.AddScatteredRay( diffuse );
		}
	}
	else if( uLobe < pDiffuseSelect + pSpecSelect )
	{
		// --- Specular lobe: anisotropic VNDF importance sampling ---
		if( alphaEff >= 1e-6 )
		{
			const Scalar u1 = sampler.Get1D();
			const Scalar u2 = sampler.Get1D();
			const Vector3 m = MicrofacetUtils::VNDF_Sample_Aniso( wi, myonb, alphaX, alphaY, u1, u2 );

			const Scalar wiDotM = Vector3Ops::Dot( wi, m );
			if( wiDotM > 0 )
			{
				const Vector3 wo = Vector3Ops::Normalize( m * (2.0 * wiDotM) - wi );
				const Scalar cosTheta = Vector3Ops::Dot( wo, n );

				if( cosTheta > 0 && Vector3Ops::Dot( wo, geomN ) > 0 )
				{
					const Scalar vndfPdf = MicrofacetUtils::VNDF_Pdf_Aniso( wi, wo, myonb, alphaX, alphaY );

					if( vndfPdf > 1e-10 )
					{
						const Scalar diffPdf = cosTheta * INV_PI;
						const Scalar msPdfHere = MicrofacetEnergyLUT::MSPdfG2Aniso( cosTheta, alphaX, alphaY, msZ );
						const Scalar mixPdf = (total > 1e-10) ?
							(wd * diffPdf + wms * msPdfHere + ws * vndfPdf) / total : vndfPdf;

						// Fresnel evaluated at microfacet normal m, not macrosurface normal
						const RISEPel specColor = ReflectanceColor( *pSpecular, ri );
						RISEPel F;
						if( fresnelMode == eFresnelConstant )
						{
							F = specColor;	// constant reflectance, no Fresnel term
						}
						else if( fresnelMode == eFresnelSchlickF0 )
						{
							const Scalar cosWoH = r_max( Scalar(0), wiDotM );	// reflection: wi·m == wo·m
							F = Optics::CalculateFresnelReflectanceSchlick<RISEPel>( specColor, cosWoH );
						}
						else if( fresnelMode == eFresnelThinFilmConductor )
						{
							// Thin-film RGB preview (albedo basis, §8); the
							// authoritative path is spectral (ScatterNM).
							// cosThetaI = half-vector cosine wiDotM (positive).
							// Dispersion-correct RGB preview: per-lambda film/substrate n,k
							// (file-based Ti/TiO2 varies across the band); thickness is
							// wavelength-independent.  ThinFilm.h stays painter-free via this functor.
							const Scalar thickness = pFilmThickness->GetValueAtNM( ri, Scalar(550) );
							auto stackAt = [&]( Scalar nm, Scalar& n0, Scalar& k0, Scalar& n1, Scalar& k1, Scalar& n2, Scalar& k2 ) {
								n0 = ri.ambientIOR; k0 = Scalar(0); // G6 ambient medium IOR (default 1.0 = air)
								n1 = pFilmIOR->GetValueAtNM( ri, nm );
								k1 = pFilmExtinction ? pFilmExtinction->GetValueAtNM( ri, nm ) : Scalar(0);
								n2 = pIOR->GetValueAtNM( ri, nm );
								k2 = pExtinction->GetValueAtNM( ri, nm );
							};
							const RISEPel Rfilm = ThinFilm::ReflectanceConductorRGBSpectral(
								wiDotM, thickness, stackAt );
							F = specColor * Rfilm;
						}
						else
						{
							const ScalarTriple iorT = pIOR->GetValuesAt(ri);
							const ScalarTriple extT = pExtinction->GetValuesAt(ri);
							const RISEPel iorPel( iorT.v[0], iorT.v[1], iorT.v[2] );
							const RISEPel extPel( extT.v[0], extT.v[1], extT.v[2] );
							// G6: ambient (incident) medium IOR from the hit context
							// (default 1.0 = air; the surrounding dielectric's n when the
							// conductor is buried, e.g. silver under enamel glass).
							const RISEPel niPel( ri.ambientIOR, ri.ambientIOR, ri.ambientIOR );
							F = specColor * Optics::CalculateConductorReflectance<RISEPel>(
								ri.ray.Dir(), m, niPel,
								iorPel, extPel );
						}

						// Height-correlated weight: kray = F * G2 / G1(wi) / pSpecSelect
						const Vector3 wi_local(
							Vector3Ops::Dot( wi, myonb.u() ),
							Vector3Ops::Dot( wi, myonb.v() ),
							Vector3Ops::Dot( wi, myonb.w() )
						);
						const Vector3 wo_local(
							Vector3Ops::Dot( wo, myonb.u() ),
							Vector3Ops::Dot( wo, myonb.v() ),
							Vector3Ops::Dot( wo, myonb.w() )
						);

						const Scalar G2 = MicrofacetUtils::GGX_G2_Aniso( alphaX, alphaY, wi_local, wo_local );
						const Scalar G1wi = MicrofacetUtils::GGX_G1_Aniso( alphaX, alphaY, wi_local );

						const RISEPel kray = (G1wi > 1e-10) ?
							F * (G2 / (G1wi * pSpecSelect)) :
							RISEPel(0,0,0);

						if( ColorMath::MaxValue( kray ) > 0 )
						{
							ScatteredRay specular;
							specular.type = ScatteredRay::eRayReflection;
							specular.ray.Set( ri.ptIntersection, wo );
							specular.kray = kray;
							specular.pdf = mixPdf;
							specular.isDelta = false;
							scattered.AddScatteredRay( specular );
						}
					}
				}
			}
		}
	}
	else
	{
		// --- Multiscatter lobe: importance-sample wo ~ (1-Ess(cosWo))*cosWo ---
		// (H6: replaces cosine-hemisphere sampling; see MicrofacetEnergyLUT.h
		// header comment above MSLobeZ/SampleMSCosTheta/MSPdf.)
		const Scalar pMSSelect = 1.0 - pDiffuseSelect - pSpecSelect;
		if( pMSSelect > 1e-10 && (1.0 - Eavg) > 1e-10 )
		{
			const Scalar u1ms = sampler.Get1D();
			const Scalar u2ms = sampler.Get1D();
			const Scalar cosTheta = MicrofacetEnergyLUT::SampleMSCosThetaG2Aniso( alphaX, alphaY, u1ms );
			const Scalar sinTheta = sqrt( r_max( Scalar(0), Scalar(1.0) - cosTheta * cosTheta ) );
			const Scalar phiMs = TWO_PI * u2ms;
			// wo's local x,y (pre-transform) are exactly sinTheta*cos/sin(phiMs)
			// in myonb's tangent frame -- reused below for the DL-77 P2
			// per-azimuth Ess_o lookup instead of re-projecting wo.
			const Scalar woLocalX = sinTheta * cos(phiMs);
			const Scalar woLocalY = sinTheta * sin(phiMs);
			const Vector3 wo = myonb.Transform( Vector3( woLocalX, woLocalY, cosTheta ) );

			if( cosTheta > 0 && Vector3Ops::Dot( wo, geomN ) > 0 )
			{
				const Scalar diffPdf = cosTheta * INV_PI;
				const Scalar specPdf = (alphaEff >= 1e-6) ?
					MicrofacetUtils::VNDF_Pdf_Aniso( wi, wo, myonb, alphaX, alphaY ) : 0;
				const Scalar msPdfHere = MicrofacetEnergyLUT::MSPdfG2Aniso( cosTheta, alphaX, alphaY, msZ );
				const Scalar mixPdf = (total > 1e-10) ?
					(wd * diffPdf + wms * msPdfHere + ws * specPdf) / total : diffPdf;

				// DL-77 P2 (per-azimuth energy term; see the top-of-Scatter()
				// Ess_i comment).
				const Scalar Ess_o = MicrofacetEnergyLUT::LookupEssG2AnisoDirectional( cosTheta, woLocalX, woLocalY, alphaX, alphaY );
				// Ess_i, cosWi computed once at the top of Scatter() (shared
				// with the direction-aware wms selection weight).

				const RISEPel specColor = ReflectanceColor( *pSpecular, ri );
				RISEPel F_ms;
				if( fresnelMode == eFresnelConstant )
				{
					// Per-bounce average is specColor itself (GGXBRDF::value's twin).
					F_ms = MicrofacetEnergyLUT::ComputeFms<RISEPel>( specColor, Eavg );
				}
				else if( fresnelMode == eFresnelSchlickF0 )
				{
					const RISEPel F_avg = SchlickFresnelAvg<RISEPel>( specColor );
					F_ms = MicrofacetEnergyLUT::ComputeFms<RISEPel>( F_avg, Eavg );
				}
				else if( fresnelMode == eFresnelThinFilmConductor )
				{
					// Thin-film multiscatter tail (thin-film hemispherical F_avg, not the
					// substrate's; tests/ThinFilmBRDFTest.cpp).  Twin of GGXBRDF::value.
					// Dispersion-correct per-lambda stack (twin of the single-scatter site).
					const Scalar thickness = pFilmThickness->GetValueAtNM( ri, Scalar(550) );
					auto stackAt = [&]( Scalar nm, Scalar& n0, Scalar& k0, Scalar& n1, Scalar& k1, Scalar& n2, Scalar& k2 ) {
						n0 = ri.ambientIOR; k0 = Scalar(0); // G6 ambient medium IOR (default 1.0 = air)
						n1 = pFilmIOR->GetValueAtNM( ri, nm );
						k1 = pFilmExtinction ? pFilmExtinction->GetValueAtNM( ri, nm ) : Scalar(0);
						n2 = pIOR->GetValueAtNM( ri, nm );
						k2 = pExtinction->GetValueAtNM( ri, nm );
					};
					const RISEPel F_avg = ThinFilm::FresnelAvgConductorRGBSpectral( thickness, stackAt );
					// specColor INSIDE the average: tinted per-bounce reflectance
					// specColor*F_avg compounds across bounces (matches single-scatter
					// specColor*Rfilm).  Pulling it outside over-brightens tinted metals.
					F_ms = MicrofacetEnergyLUT::ComputeFms<RISEPel>( specColor * F_avg, Eavg );
				}
				else
				{
					const ScalarTriple iorT = pIOR->GetValuesAt(ri);
					const ScalarTriple extT = pExtinction->GetValuesAt(ri);
					const RISEPel ior( iorT.v[0], iorT.v[1], iorT.v[2] );
					const RISEPel ext( extT.v[0], extT.v[1], extT.v[2] );
					const RISEPel niPel( ri.ambientIOR, ri.ambientIOR, ri.ambientIOR ); // G6 ambient IOR (default 1.0 = air)
					const RISEPel F_avg = MicrofacetEnergyLUT::ComputeFresnelAvg<RISEPel>( n, niPel, ior, ext );
					// specColor INSIDE the average (tinted per-bounce reflectance
					// specColor*F_avg compounds; matches single-scatter specColor*fresnel).
					F_ms = MicrofacetEnergyLUT::ComputeFms<RISEPel>( specColor * F_avg, Eavg );
				}

				// H6: honest f*cos/pdf estimator (was the hard-coded
				// (1-Ess_o)(1-Ess_i)/((1-Eavg)*pMSSelect) constant that
				// assumed (1-Ess)==(1-Eavg) and blew up at grazing cosWi).
				// f_ms (the BRDF value) is UNCHANGED: F_ms*(1-Ess_o)*(1-Ess_i)/(PI*(1-Eavg)).
				const RISEPel f_ms = F_ms * ((1.0 - Ess_o) * (1.0 - Ess_i) * INV_PI / (1.0 - Eavg));
				const RISEPel kray = (msPdfHere > 1e-14) ?
					f_ms * (cosTheta / (msPdfHere * pMSSelect)) : RISEPel(0,0,0);

				if( ColorMath::MaxValue( kray ) > 0 )
				{
					ScatteredRay ms;
					ms.type = ScatteredRay::eRayDiffuse;
					ms.ray.Set( ri.ptIntersection, wo );
					ms.kray = kray;
					ms.pdf = mixPdf;
					ms.isDelta = false;
					scattered.AddScatteredRay( ms );
				}
			}
		}
	}
}

void GGXSPF::ScatterNM(
	const RayIntersectionGeometric& ri,
	ISampler& sampler,
	const Scalar nm,
	ScatteredRayContainer& scattered,
	const IORStack& ior_stack
	) const
{
	OrthonormalBasis3D myonb = ri.onb;

	if( Vector3Ops::Dot(ri.ray.Dir(), ri.onb.w()) > NEARZERO ) {
		myonb.FlipW();
	}
	myonb = ApplyTangentRotation( myonb, pTangentRotation, pTangentRotationScalar, ri );	// Landing 8

	const Vector3 n = myonb.w();
	const Vector3 wi = Vector3Ops::Normalize( -(ri.ray.Dir()) );

	// Geometric-horizon gate: GlintModifier can tilt the shading normal up
	// to 60 deg off the true surface, so a wo that validates against the
	// (tilted) shading normal can still point below the geometric surface --
	// the continuation ray then tunnels into the solid.  Orient the
	// geometric normal to the shading-normal side once here and gate every
	// lobe's sample against it below.  Degenerate vGeomNormal (SquaredModulus
	// guard, matches GlintModifier.cpp) falls back to the shading normal,
	// making the gate a no-op.
	// (ray-anchor sweep: geomN's orientation is anchored to ri.ray.Dir(), not to the shading normal, so a glint tilt cannot flip the gate to the wrong side.)
	const Vector3& geomNRaw = ( Vector3Ops::SquaredModulus( ri.vGeomNormal ) > Scalar(1e-12) )
		? ri.vGeomNormal : n;
	const Vector3 geomN = ( Vector3Ops::Dot( geomNRaw, ri.ray.Dir() ) < 0 ) ? geomNRaw : -geomNRaw;

	Scalar alphaX = r_max( pAlphaX->GetValueAtNM(ri,nm), Scalar(1e-4) );
	Scalar alphaY = r_max( pAlphaY->GetValueAtNM(ri,nm), Scalar(1e-4) );

	if( ri.glossyFilterWidth > 0 ) {
		alphaX = r_min( alphaX + ri.glossyFilterWidth, Scalar(1.0) );
		alphaY = r_min( alphaY + ri.glossyFilterWidth, Scalar(1.0) );
	}

	const Scalar alphaEff = sqrt( alphaX * alphaY );

	// 3-lobe mixture weights.  DL-64 / P2-1 (see Scatter()'s twin comment):
	// `ws` uses the hemispherical Fresnel-weighted albedo
	// (GGXInterfaceFresnel::MeanNM) ONLY in eFresnelSchlickF0 mode, where
	// raw F0 can collapse to exactly zero despite real grazing energy.
	// eFresnelConductor / eFresnelThinFilmConductor / eFresnelConstant keep
	// the pre-DL-64 raw-tint weight (`wsF0`) -- calling MeanNM unconditionally there
	// costs a 21-tap LUT average or a 21-node x 32-wavelength Airy
	// quadrature on every call for no correctness benefit.  `wsF0` also
	// remains the true per-wavelength painter sample for the
	// per-direction Fresnel evaluations below (specColor/F0), which are
	// unaffected by this fix.
	const Scalar wd = ReflectanceColorNM( *pDiffuse, ri, nm );
	const Scalar wsF0 = ReflectanceColorNM( *pSpecular, ri, nm );
	const GGXInterfaceFresnel interfaceFresnel { ri, fresnelMode, *pSpecular, *pIOR, *pExtinction, pFilmIOR, pFilmExtinction, pFilmThickness };
	const Scalar ws = (fresnelMode == eFresnelSchlickF0) ? interfaceFresnel.MeanNM( nm ) : wsF0;
	// DL-77 (fixed, see Scatter()'s twin comment): LookupEavgG2Aniso/
	// MSLobeZG2Aniso resolve the anisotropy-ratio dimension the plain
	// isotropized alphaEff lookup was missing.
	const Scalar Eavg = MicrofacetEnergyLUT::LookupEavgG2Aniso( alphaX, alphaY );
	// H6: direction-aware MS selection weight (see Scatter()'s twin
	// comment).  DL-77 P2: per-azimuth energy term (wi's local x,y).
	const Scalar cosWi = Vector3Ops::Dot( wi, n );
	const Scalar wiLocalX = Vector3Ops::Dot( wi, myonb.u() );
	const Scalar wiLocalY = Vector3Ops::Dot( wi, myonb.v() );
	const Scalar Ess_i = MicrofacetEnergyLUT::LookupEssG2AnisoDirectional( cosWi, wiLocalX, wiLocalY, alphaX, alphaY );
	const Scalar wms = ws * (1.0 - Ess_i);
	const Scalar total = wd + ws + wms;
	const Scalar msZ = MicrofacetEnergyLUT::MSLobeZG2Aniso( alphaX, alphaY );

	const Scalar pDiffuseSelect = (total > 1e-10) ? wd / total : 1.0;
	const Scalar pSpecSelect    = (total > 1e-10) ? ws / total : 0.0;

	const Scalar uLobe = sampler.Get1D();

	if( uLobe < pDiffuseSelect )
	{
		// --- Diffuse lobe ---
		const Scalar ptrandU = sampler.Get1D();
		const Scalar ptrandV = sampler.Get1D();
		const Point2 ptrand( ptrandU, ptrandV );
		const Vector3 wo = GeometricUtilities::CreateDiffuseVector( myonb, ptrand );
		const Scalar cosTheta = Vector3Ops::Dot( wo, n );

		if( cosTheta > 0 && Vector3Ops::Dot( wo, geomN ) > 0 )
		{
			const Scalar diffPdf = cosTheta * INV_PI;
			const Scalar specPdf = (alphaEff >= 1e-6) ?
				MicrofacetUtils::VNDF_Pdf_Aniso( wi, wo, myonb, alphaX, alphaY ) : 0;
			const Scalar msPdfHere = MicrofacetEnergyLUT::MSPdfG2Aniso( cosTheta, alphaX, alphaY, msZ );
			const Scalar mixPdf = (total > 1e-10) ?
				(wd * diffPdf + wms * msPdfHere + ws * specPdf) / total : diffPdf;

			// wd already holds the guarded sample for this call; `interfaceFresnel`
			// is the same instance computed above for the wsSel weight (DL-64) --
			// reused here for the diffuse entry/exit transmission (DL-37).
			const Scalar krayNM = (wd / pDiffuseSelect) *
				GGXInterfaceFresnel::Transmission( interfaceFresnel.DirectionalNM(cosWi,nm), interfaceFresnel.DirectionalNM(cosTheta,nm) );

			ScatteredRay diffuse;
			diffuse.type = ScatteredRay::eRayDiffuse;
			diffuse.ray.Set( ri.ptIntersection, wo );
			diffuse.krayNM = krayNM;
			diffuse.pdf = mixPdf;
			diffuse.isDelta = false;
			scattered.AddScatteredRay( diffuse );
		}
	}
	else if( uLobe < pDiffuseSelect + pSpecSelect )
	{
		// --- Specular lobe ---
		if( alphaEff >= 1e-6 )
		{
			const Scalar u1 = sampler.Get1D();
			const Scalar u2 = sampler.Get1D();
			const Vector3 m = MicrofacetUtils::VNDF_Sample_Aniso( wi, myonb, alphaX, alphaY, u1, u2 );

			const Scalar wiDotM = Vector3Ops::Dot( wi, m );
			if( wiDotM > 0 )
			{
				const Vector3 wo = Vector3Ops::Normalize( m * (2.0 * wiDotM) - wi );
				const Scalar cosTheta = Vector3Ops::Dot( wo, n );

				if( cosTheta > 0 && Vector3Ops::Dot( wo, geomN ) > 0 )
				{
					const Scalar vndfPdf = MicrofacetUtils::VNDF_Pdf_Aniso( wi, wo, myonb, alphaX, alphaY );

					if( vndfPdf > 1e-10 )
					{
						const Scalar diffPdf = cosTheta * INV_PI;
						const Scalar msPdfHere = MicrofacetEnergyLUT::MSPdfG2Aniso( cosTheta, alphaX, alphaY, msZ );
						const Scalar mixPdf = (total > 1e-10) ?
							(wd * diffPdf + wms * msPdfHere + ws * vndfPdf) / total : vndfPdf;

						// Fresnel evaluated at microfacet normal m
						// (wsF0 holds the raw painter F0 sample for this call -- the true
						// per-direction Fresnel input, independent of the DL-64 wsSel
						// selection-weight fix above)
						const Scalar specColor = wsF0;
						Scalar F;
						if( fresnelMode == eFresnelConstant )
						{
							F = specColor;	// constant reflectance, no Fresnel term
						}
						else if( fresnelMode == eFresnelSchlickF0 )
						{
							const Scalar cosWoH = r_max( Scalar(0), wiDotM );
							F = Optics::CalculateFresnelReflectanceSchlick<Scalar>( specColor, cosWoH );
						}
						else if( fresnelMode == eFresnelThinFilmConductor )
						{
							// Thin-film interference: air / oxide-film / metal
							// stack evaluated EXACTLY at the hero wavelength
							// (docs/THIN_FILM_INTERFERENCE.md §7).  cosThetaI is
							// the half-vector cosine |wi·m| (== wiDotM, already
							// positive here).  Substrate n,k = pIOR/pExtinction;
							// film n,k,thickness = the dedicated slots; ambient
							// = ri.ambientIOR (G6: incident medium n(λ); default
							// 1.0 = air), k=0.  MUST stay identical to
							// GGXBRDF::valueNM (the HWSS companion path).
							const Scalar Rfilm = ThinFilm::ReflectanceConductor(
								wiDotM, nm,
								ri.ambientIOR, 0.0,
								pFilmIOR->GetValueAtNM(ri,nm), ( pFilmExtinction ? pFilmExtinction->GetValueAtNM(ri,nm) : Scalar(0) ),
								pFilmThickness->GetValueAtNM(ri,nm),
								pIOR->GetValueAtNM(ri,nm), pExtinction->GetValueAtNM(ri,nm) );
							F = specColor * Rfilm;
						}
						else
						{
							// G6: ambient (incident) medium IOR from the hit context —
							// in NM this is the true per-wavelength n(λ) DielectricSPF
							// pushed, so it is dispersion-correct.  Default 1.0 = air.
							const Scalar fresnel = Optics::CalculateConductorReflectance(
								ri.ray.Dir(), m, ri.ambientIOR,
								pIOR->GetValueAtNM(ri,nm), pExtinction->GetValueAtNM(ri,nm) );
							F = specColor * fresnel;
						}

						const Vector3 wi_local(
							Vector3Ops::Dot( wi, myonb.u() ),
							Vector3Ops::Dot( wi, myonb.v() ),
							Vector3Ops::Dot( wi, myonb.w() )
						);
						const Vector3 wo_local(
							Vector3Ops::Dot( wo, myonb.u() ),
							Vector3Ops::Dot( wo, myonb.v() ),
							Vector3Ops::Dot( wo, myonb.w() )
						);

						const Scalar G2 = MicrofacetUtils::GGX_G2_Aniso( alphaX, alphaY, wi_local, wo_local );
						const Scalar G1wi = MicrofacetUtils::GGX_G1_Aniso( alphaX, alphaY, wi_local );

						const Scalar krayNM = (G1wi > 1e-10) ?
							F * G2 / (G1wi * pSpecSelect) : 0;

						if( krayNM > 0 )
						{
							ScatteredRay specular;
							specular.type = ScatteredRay::eRayReflection;
							specular.ray.Set( ri.ptIntersection, wo );
							specular.krayNM = krayNM;
							specular.pdf = mixPdf;
							specular.isDelta = false;
							scattered.AddScatteredRay( specular );
						}
					}
				}
			}
		}
	}
	else
	{
		// --- Multiscatter lobe: importance-sample wo ~ (1-Ess(cosWo))*cosWo ---
		const Scalar pMSSelect = 1.0 - pDiffuseSelect - pSpecSelect;
		if( pMSSelect > 1e-10 && (1.0 - Eavg) > 1e-10 )
		{
			const Scalar u1ms = sampler.Get1D();
			const Scalar u2ms = sampler.Get1D();
			const Scalar cosTheta = MicrofacetEnergyLUT::SampleMSCosThetaG2Aniso( alphaX, alphaY, u1ms );
			const Scalar sinTheta = sqrt( r_max( Scalar(0), Scalar(1.0) - cosTheta * cosTheta ) );
			const Scalar phiMs = TWO_PI * u2ms;
			// wo's local x,y (pre-transform); see Scatter()'s twin comment.
			const Scalar woLocalX = sinTheta * cos(phiMs);
			const Scalar woLocalY = sinTheta * sin(phiMs);
			const Vector3 wo = myonb.Transform( Vector3( woLocalX, woLocalY, cosTheta ) );

			if( cosTheta > 0 && Vector3Ops::Dot( wo, geomN ) > 0 )
			{
				const Scalar diffPdf = cosTheta * INV_PI;
				const Scalar specPdf = (alphaEff >= 1e-6) ?
					MicrofacetUtils::VNDF_Pdf_Aniso( wi, wo, myonb, alphaX, alphaY ) : 0;
				const Scalar msPdfHere = MicrofacetEnergyLUT::MSPdfG2Aniso( cosTheta, alphaX, alphaY, msZ );
				const Scalar mixPdf = (total > 1e-10) ?
					(wd * diffPdf + wms * msPdfHere + ws * specPdf) / total : diffPdf;

				// DL-77 P2 (per-azimuth energy term; see Scatter()'s twin comment).
				const Scalar Ess_o = MicrofacetEnergyLUT::LookupEssG2AnisoDirectional( cosTheta, woLocalX, woLocalY, alphaX, alphaY );
				// Ess_i, cosWi computed once at the top of ScatterNM().

				Scalar F_ms;
				if( fresnelMode == eFresnelConstant )
				{
					// Per-bounce average is the specular colour (GGXBRDF::valueNM's twin).
					F_ms = MicrofacetEnergyLUT::ComputeFms<Scalar>( wsF0, Eavg );
				}
				else if( fresnelMode == eFresnelSchlickF0 )
				{
					// wsF0 holds the raw painter F0 sample for this call (see the
					// specular-branch note above)
					const Scalar F0 = wsF0;
					const Scalar F_avg = SchlickFresnelAvg<Scalar>( F0 );
					F_ms = MicrofacetEnergyLUT::ComputeFms<Scalar>( F_avg, Eavg );
				}
				else if( fresnelMode == eFresnelThinFilmConductor )
				{
					// Thin-film multiscatter tail at the hero wavelength (thin-film
					// hemispherical F_avg).  Twin of GGXBRDF::valueNM.
					const Scalar F_avg = ThinFilm::FresnelAvgConductor(
						nm, ri.ambientIOR, 0.0, // G6 ambient medium n(λ), k=0 (default 1.0 = air)
						pFilmIOR->GetValueAtNM(ri,nm), ( pFilmExtinction ? pFilmExtinction->GetValueAtNM(ri,nm) : Scalar(0) ),
						pFilmThickness->GetValueAtNM(ri,nm),
						pIOR->GetValueAtNM(ri,nm), pExtinction->GetValueAtNM(ri,nm) );
					// specColor INSIDE the average: the tinted per-bounce reflectance
					// specColor*F_avg compounds across bounces (matches single-scatter
					// specColor*Rfilm).  Pulling it outside over-brightens tinted metals.
					// (wsF0 holds the raw painter F0 sample for this call; see above)
					const Scalar specColor = wsF0;
					F_ms = MicrofacetEnergyLUT::ComputeFms<Scalar>( specColor * F_avg, Eavg );
				}
				else
				{
					const Scalar iorVal = pIOR->GetValueAtNM(ri,nm);
					const Scalar extVal = pExtinction->GetValueAtNM(ri,nm);
					// G6: ambient medium IOR from the hit context (per-wavelength n(λ)
					// in NM; default 1.0 = air).
					const Scalar F_avg = MicrofacetEnergyLUT::ComputeFresnelAvg<Scalar>( n, ri.ambientIOR, iorVal, extVal );
					// specColor INSIDE the average (tinted per-bounce reflectance
					// specColor*F_avg compounds; matches single-scatter specColor*fresnel).
					// (wsF0 holds the raw painter F0 sample for this call; see above)
					const Scalar specColor = wsF0;
					F_ms = MicrofacetEnergyLUT::ComputeFms<Scalar>( specColor * F_avg, Eavg );
				}

				// H6: honest f*cos/pdf estimator (see Scatter()'s twin comment).
				const Scalar f_ms = F_ms * (1.0 - Ess_o) * (1.0 - Ess_i) * INV_PI / (1.0 - Eavg);
				const Scalar krayNM = (msPdfHere > 1e-14) ?
					f_ms * cosTheta / (msPdfHere * pMSSelect) : 0;

				if( krayNM > 0 )
				{
					ScatteredRay ms;
					ms.type = ScatteredRay::eRayDiffuse;
					ms.ray.Set( ri.ptIntersection, wo );
					ms.krayNM = krayNM;
					ms.pdf = mixPdf;
					ms.isDelta = false;
					scattered.AddScatteredRay( ms );
				}
			}
		}
	}
}

Scalar GGXSPF::Pdf(
	const RayIntersectionGeometric& ri,
	const Vector3& wo,
	const IORStack& ior_stack
	) const
{
	OrthonormalBasis3D myonb = ri.onb;
	if( Vector3Ops::Dot(ri.ray.Dir(), ri.onb.w()) > NEARZERO ) {
		myonb.FlipW();
	}
	myonb = ApplyTangentRotation( myonb, pTangentRotation, pTangentRotationScalar, ri );	// Landing 8

	const Vector3 n = myonb.w();
	const Vector3 woNorm = Vector3Ops::Normalize( wo );
	const Scalar cosTheta = Vector3Ops::Dot( woNorm, n );
	if( cosTheta <= 0 ) return 0;

	// Geometric-horizon gate (MIS consistency with Scatter's sampler-side
	// gate): a wo the sampler can no longer emit contributes zero density.
	const Vector3& geomNRaw = ( Vector3Ops::SquaredModulus( ri.vGeomNormal ) > Scalar(1e-12) )
		? ri.vGeomNormal : n;
	const Vector3 geomN = ( Vector3Ops::Dot( geomNRaw, ri.ray.Dir() ) < 0 ) ? geomNRaw : -geomNRaw;
	if( Vector3Ops::Dot( woNorm, geomN ) <= 0 ) return 0;

	const Vector3 wi = Vector3Ops::Normalize( -(ri.ray.Dir()) );

	Scalar alphaX = r_max( pAlphaX->GetValuesAt(ri).v[0], Scalar(1e-4) );
	Scalar alphaY = r_max( pAlphaY->GetValuesAt(ri).v[0], Scalar(1e-4) );
	if( ri.glossyFilterWidth > 0 ) {
		alphaX = r_min( alphaX + ri.glossyFilterWidth, Scalar(1.0) );
		alphaY = r_min( alphaY + ri.glossyFilterWidth, Scalar(1.0) );
	}
	const Scalar alphaEff = sqrt( alphaX * alphaY );

	// 3-lobe mixture PDF weighted by painter albedos.  DL-64 / P2-1: `ws`
	// matches the mixture Scatter() actually samples from -- the
	// hemispherical Fresnel-weighted albedo ONLY in eFresnelSchlickF0
	// mode (see Scatter()'s twin comment for why the other modes keep
	// the cheap raw-tint weight); otherwise this reported density would
	// disagree with the sampler it is meant to describe (MIS /
	// SPFPdfConsistencyTest).
	const Scalar wd = ColorMath::MaxValue( ReflectanceColor( *pDiffuse, ri ) );
	const GGXInterfaceFresnel interfaceFresnel { ri, fresnelMode, *pSpecular, *pIOR, *pExtinction, pFilmIOR, pFilmExtinction, pFilmThickness };
	const Scalar ws = (fresnelMode == eFresnelSchlickF0)
		? ColorMath::MaxValue( interfaceFresnel.Mean() )
		: ColorMath::MaxValue( ReflectanceColor( *pSpecular, ri ) );
	// H6: direction-aware MS selection weight (see Scatter()'s twin
	// comment).  DL-77 P2: per-azimuth energy term (wi's local x,y),
	// matching Scatter()/ScatterNM()'s wms so the reported density stays
	// consistent with what they actually sample from.
	const Scalar cosWi = Vector3Ops::Dot( wi, n );
	const Scalar wiLocalX = Vector3Ops::Dot( wi, myonb.u() );
	const Scalar wiLocalY = Vector3Ops::Dot( wi, myonb.v() );
	const Scalar wms = ws * (1.0 - MicrofacetEnergyLUT::LookupEssG2AnisoDirectional( cosWi, wiLocalX, wiLocalY, alphaX, alphaY ));
	const Scalar total = wd + ws + wms;
	if( total < 1e-10 ) return cosTheta * INV_PI;

	const Scalar diffPdf = cosTheta * INV_PI;
	const Scalar specPdf = (alphaEff >= 1e-6) ?
		MicrofacetUtils::VNDF_Pdf_Aniso( wi, woNorm, myonb, alphaX, alphaY ) : 0;
	const Scalar msPdfHere = MicrofacetEnergyLUT::MSPdfG2Aniso( cosTheta, alphaX, alphaY, MicrofacetEnergyLUT::MSLobeZG2Aniso( alphaX, alphaY ) );

	return (wd * diffPdf + wms * msPdfHere + ws * specPdf) / total;
}

Scalar GGXSPF::PdfNM(
	const RayIntersectionGeometric& ri,
	const Vector3& wo,
	const Scalar nm,
	const IORStack& ior_stack
	) const
{
	OrthonormalBasis3D myonb = ri.onb;
	if( Vector3Ops::Dot(ri.ray.Dir(), ri.onb.w()) > NEARZERO ) {
		myonb.FlipW();
	}
	myonb = ApplyTangentRotation( myonb, pTangentRotation, pTangentRotationScalar, ri );	// Landing 8

	const Vector3 n = myonb.w();
	const Vector3 woNorm = Vector3Ops::Normalize( wo );
	const Scalar cosTheta = Vector3Ops::Dot( woNorm, n );
	if( cosTheta <= 0 ) return 0;

	// Geometric-horizon gate (MIS consistency with Scatter's sampler-side
	// gate): a wo the sampler can no longer emit contributes zero density.
	const Vector3& geomNRaw = ( Vector3Ops::SquaredModulus( ri.vGeomNormal ) > Scalar(1e-12) )
		? ri.vGeomNormal : n;
	const Vector3 geomN = ( Vector3Ops::Dot( geomNRaw, ri.ray.Dir() ) < 0 ) ? geomNRaw : -geomNRaw;
	if( Vector3Ops::Dot( woNorm, geomN ) <= 0 ) return 0;

	const Vector3 wi = Vector3Ops::Normalize( -(ri.ray.Dir()) );

	Scalar alphaX = r_max( pAlphaX->GetValueAtNM(ri,nm), Scalar(1e-4) );
	Scalar alphaY = r_max( pAlphaY->GetValueAtNM(ri,nm), Scalar(1e-4) );
	if( ri.glossyFilterWidth > 0 ) {
		alphaX = r_min( alphaX + ri.glossyFilterWidth, Scalar(1.0) );
		alphaY = r_min( alphaY + ri.glossyFilterWidth, Scalar(1.0) );
	}
	const Scalar alphaEff = sqrt( alphaX * alphaY );

	// 3-lobe mixture PDF weighted by per-wavelength albedos.  DL-64 /
	// P2-1: `ws` matches the mixture ScatterNM() actually samples from --
	// the hemispherical Fresnel-weighted albedo ONLY in eFresnelSchlickF0
	// mode (see ScatterNM()'s twin comment).
	const Scalar wd = ReflectanceColorNM( *pDiffuse, ri, nm );
	const GGXInterfaceFresnel interfaceFresnel { ri, fresnelMode, *pSpecular, *pIOR, *pExtinction, pFilmIOR, pFilmExtinction, pFilmThickness };
	const Scalar ws = (fresnelMode == eFresnelSchlickF0) ? interfaceFresnel.MeanNM( nm ) : ReflectanceColorNM( *pSpecular, ri, nm );
	// H6: direction-aware MS selection weight (see Scatter()'s twin
	// comment).  DL-77 P2: per-azimuth energy term (wi's local x,y),
	// matching Scatter()/ScatterNM()'s wms so the reported density stays
	// consistent with what they actually sample from.
	const Scalar cosWi = Vector3Ops::Dot( wi, n );
	const Scalar wiLocalX = Vector3Ops::Dot( wi, myonb.u() );
	const Scalar wiLocalY = Vector3Ops::Dot( wi, myonb.v() );
	const Scalar wms = ws * (1.0 - MicrofacetEnergyLUT::LookupEssG2AnisoDirectional( cosWi, wiLocalX, wiLocalY, alphaX, alphaY ));
	const Scalar total = wd + ws + wms;
	if( total < 1e-10 ) return cosTheta * INV_PI;

	const Scalar diffPdf = cosTheta * INV_PI;
	const Scalar specPdf = (alphaEff >= 1e-6) ?
		MicrofacetUtils::VNDF_Pdf_Aniso( wi, woNorm, myonb, alphaX, alphaY ) : 0;
	const Scalar msPdfHere = MicrofacetEnergyLUT::MSPdfG2Aniso( cosTheta, alphaX, alphaY, MicrofacetEnergyLUT::MSLobeZG2Aniso( alphaX, alphaY ) );

	return (wd * diffPdf + wms * msPdfHere + ws * specPdf) / total;
}
