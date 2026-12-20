//////////////////////////////////////////////////////////////////////
//
//  DielectricSPF.cpp - Implementation of dielectric SPF
//
//  Author: Aravind Krishnaswamy
//  Date of Birth: May 21, 2003
//  Tabs: 4
//  Comments:  
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "DielectricSPF.h"
#include "../Utilities/GeometricUtilities.h"
#include "../Interfaces/ILog.h"
#include "../Utilities/Optics.h"
#include "../Utilities/ThinFilm.h"
#include "../Utilities/IORStackSeeding.h"
#include "../Utilities/FiniteMath.h"
#include "../Interfaces/IContinuationClosure.h"
#include <memory>

using namespace RISE;
using namespace RISE::Implementation;

// The stack-allocated AR path caps at DielectricSPF::kMaxARLayers; the TMM it
// forwards to caps at ThinFilm::kMaxFilms.  They MUST agree or a scene could
// author more layers than the TMM evaluates (silent truncation of coating).
static_assert( DielectricSPF::kMaxARLayers == RISE::ThinFilm::kMaxFilms,
	"DielectricSPF::kMaxARLayers must match ThinFilm::kMaxFilms" );

DielectricSPF::ARStack DielectricSPF::BuildARStack(
	const Scalar* n, const Scalar* k, const Scalar* t, int nLayers )
{
	ARStack out;
	if( nLayers < 0 || !n || !t ) nLayers = 0;
	if( nLayers > kMaxARLayers ) nLayers = kMaxARLayers;
	out.nLayers = nLayers;
	for( int i = 0; i < nLayers; ++i ) {
		out.n[i] = n[i];
		out.k[i] = k ? k[i] : Scalar(0);	// k array optional (transparent AR)
		out.t[i] = t[i];
	}
	for( int i = nLayers; i < kMaxARLayers; ++i ) {
		out.n[i] = out.k[i] = out.t[i] = Scalar(0);
	}
	return out;
}

DielectricSPF::DielectricSPF(
	const IScalarPainter& tau_,
	const IScalarPainter& ri,
	const IScalarPainter& s,
	const bool hg,
	const Scalar* arN_, const Scalar* arK_, const Scalar* arThickness_,
	int arNLayers_
	) :
  pTau( &tau_ ),
  pRIndex( &ri ),
  pScat( &s ),
  bHG( hg ),
  arStack( BuildARStack( arN_, arK_, arThickness_, arNLayers_ ) )
{
	pTau->addref();
	pRIndex->addref();
	pScat->addref();
}

DielectricSPF::~DielectricSPF( )
{
	safe_release( pTau );
	safe_release( pRIndex );
	safe_release( pScat );
}

void DielectricSPF::SetTransmittance( const IScalarPainter& v )
{
	v.addref();
	safe_release( pTau );
	pTau = &v;
}

void DielectricSPF::SetIOR( const IScalarPainter& v )
{
	v.addref();
	safe_release( pRIndex );
	pRIndex = &v;
}

// DL-24 review round 2, P1-A.  The warp is active exactly where
// GenerateScatteredRay draws a non-zero `alpha`: Henyey-Greenstein for
// g < 1, the Phong cone for scattering < 1e6 (the delta pass-through
// convention).  The shading-vs-geometric tilt test is exact up to the
// normalisation round-off of the two normals: a residual wedge of at most
// ~1.4e-6 rad between the planes (1 - cos < 1e-12) is treated as none.
bool DielectricSPF::SelectionMassIsDeterministic(
	const RayIntersectionGeometric& ri,
	const Scalar nm
	) const
{
	bool warp = false;
	if( nm > 0 ) {
		const Scalar v = pScat->GetValueAtNM( ri, nm );
		warp = bHG ? ( v < 1 ) : ( v < 1000000.0 );
	} else {
		const ScalarTriple v = pScat->GetValuesAt( ri );
		for( int i = 0; i < 3; i++ ) {
			warp = warp || ( bHG ? ( v.v[i] < 1 ) : ( v.v[i] < 1000000.0 ) );
		}
	}
	if( !warp ) {
		return true;
	}
	// A degenerate geometric normal makes DielectricSPF clip against the
	// shading normal itself (its own nEff fallback): no wedge exists.
	if( !( Vector3Ops::SquaredModulus( ri.vGeomNormal ) > Scalar( 1e-12 ) ) ) {
		return true;
	}
	const Scalar c = fabs( Vector3Ops::Dot( Vector3Ops::Normalize( ri.vGeomNormal ), ri.onb.w() ) );
	return c >= Scalar( 1 ) - Scalar( 1e-12 );
}

void DielectricSPF::SetScattering( const IScalarPainter& v )
{
	v.addref();
	safe_release( pScat );
	pScat = &v;
}

//! Unpolarized reflectance of the AR stack for one interface crossing.
//! The stack is authored ambient(air)->substrate(medium); a ray crossing from
//! OUTSIDE traverses it in that order, while one crossing from INSIDE meets the
//! substrate-adjacent layer first, so the layer order (and endpoints) reverse.
//! `nIncident`/`nSubstrate` are the real indices on the incoming / outgoing
//! side of THIS crossing.  Falls back to the exact Airy single-film result at
//! nLayers==1 (ReflectanceConductorStack is algebraically identical there).
static Scalar ARStackReflectance(
	const DielectricSPF::ARStack& s, bool fromInside,
	Scalar cosI, Scalar lam, Scalar nIncident, Scalar nSubstrate )
{
	const int nF = s.nLayers;
	RISE::ThinFilm::Complex film[ DielectricSPF::kMaxARLayers ];
	Scalar                  thick[ DielectricSPF::kMaxARLayers ];
	for( int i = 0; i < nF; ++i ) {
		const int src = fromInside ? ( nF - 1 - i ) : i;
		film[i]  = RISE::ThinFilm::detail::MakeIndex( s.n[src], s.k[src] );
		thick[i] = s.t[src];
	}
	const RISE::ThinFilm::Complex N0 = RISE::ThinFilm::detail::MakeIndex( nIncident,  0.0 );
	const RISE::ThinFilm::Complex Ns = RISE::ThinFilm::detail::MakeIndex( nSubstrate, 0.0 );
	return RISE::ThinFilm::ReflectanceConductorStack( cosI, lam, N0, film, thick, nF, Ns );
}

bool DielectricSPF::EvaluateSpecularFresnelAfterRefraction(Scalar cosI,Scalar etaI,Scalar etaT,
    bool exiting,Scalar nm,Scalar& reflectance) const
{
    if(arStack.nLayers==0) return false;
    reflectance=ARStackReflectance(arStack,exiting,cosI,nm,etaI,etaT);
    return true;
}

bool DielectricSPF::EvaluateSpecularFresnel( Scalar cosI, Scalar etaI, Scalar etaT,
	bool exiting, Scalar nm, Scalar& reflectance ) const
{
	if( arStack.nLayers == 0 ) return false;
	// Use the SPF's Snell/TIR classifier before evaluating its fixed film
	// stack. Canonical incidence retains the caller's solved cosine/indices.
	Vector3 refracted( std::sqrt( r_max( Scalar(0), Scalar(1)-cosI*cosI ) ), -cosI, 0 );
	if( !Optics::CalculateRefractedRay( Vector3(0,1,0), etaI, etaT, refracted ) ) {
		reflectance = 1;
	} else {
		EvaluateSpecularFresnelAfterRefraction(cosI,etaI,etaT,exiting,nm,reflectance);
	}
	return true;
}

//! Returns true if there was reflection
Scalar DielectricSPF::GenerateScatteredRay(
	ScatteredRay& dielectric,									///< [out] Scattered dielectric ray
	ScatteredRay& fresnel,										///< [out] Scattered fresnel or reflected ray
	bool& bDielectric,											///< [out] Dielectric ray exists?
	bool& bFresnel,												///< [out] Fresnel ray exists?
	const bool bFromInside,
	const RayIntersectionGeometric& ri,							///< [in] Geometric intersection details for point of intersection
	const Point2& random,										///< [in] Two canonical random numbers
	const Scalar scatfunc,
	const Scalar rIndex,
	const Scalar nm,
	const IORStack& ior_stack,								///< [in] Index of refraction stack
	const bool bAllocateStacks
	) const
{
	dielectric.type = ScatteredRay::eRayRefraction;
	dielectric.isDelta = true;
	dielectric.pdf = 1.0;
	fresnel.type = ScatteredRay::eRayReflection;
	fresnel.isDelta = true;
	fresnel.pdf = 1.0;

	Vector3	refracted = ri.ray.Dir();
	Scalar		ref=0;

	bDielectric = bFresnel = true;

	// Geometric-horizon reference (DL-111, 2026-09-17).  GlintModifier can
	// tilt the shading normal up to 60 deg off the true surface, and a bump
	// or normal map or a smooth-shaded mesh's interpolated normal does the
	// same more mildly, so a direction that validates against the (tilted)
	// SHADING normal can still be on the wrong side of the actual surface.
	// Both lobes below need a reference that no shading tilt can move:
	//
	//   * the Fresnel reflection must stay on the side the incoming ray
	//     arrived from,      Dot(dir, geomN) > 0;
	//   * the transmission must cross to the other side,
	//                        Dot(dir, geomN) < 0   ==   Dot(dir, throughSurface) > 0.
	//
	// `geomN` is therefore RAY-ANCHORED -- flipped to oppose
	// `ri.ray.Dir()` -- which makes those two half-spaces exact
	// complements and, crucially, makes ONE expression correct for BOTH
	// crossings: on entry it is the outward normal, on exit the inward
	// one.
	//
	// This REPLACES an `nEff`-anchored rule (`nEff = bFromInside ?
	// -onb.w() : onb.w()`, oriented by `Dot(geomNRaw, nEff) >= 0`) whose
	// own comment argued it was "provably equivalent to the ray-anchor
	// rule used elsewhere".  It is not, on a DOUBLE-SIDED triangle mesh:
	// there the geometry flips BOTH normals to face the incoming ray
	// (`bGeomNormalOrientedToRay`), so at an EXIT hit `onb.w()` points
	// INWARD and `nEff = -onb.w()` lands outward -- the opposite of the
	// ray-opposing side.  The gate then inverted: measured on a
	// double-sided dielectric slab's inside face, 100% of the internal
	// Fresnel reflection was DROPPED at zero tilt (no bump map needed),
	// and past 45 deg of tilt it was EMITTED pointing out of the solid
	// while still carrying the interior IOR stack
	// (tests/TransmissionPushGateTest.cpp sub-test 3).  Ray-anchoring is
	// also the convention `a4fb884d` established for GGXSPF after the
	// same class of inversion (tests/GlintModifierTest.cpp Test 8d).
	//
	// `ri.vGeomNormal` is recovered through `HasTrueGeomSide()` /
	// `UnflippedGeomNormal()` (DL-70) first.  The un-flip is immaterial to
	// the ray-anchored composite itself, but `HasTrueGeomSide()` also
	// excludes `HairGeometry`, whose normal is FABRICATED from the ray
	// (`bGeomNormalRayDerived`) and so carries no genuine second side:
	// there, as for a degenerate normal (SquaredModulus guard, matching
	// GlintModifier.cpp), fall back to the shading normal and the gates
	// become no-ops.
	const Vector3 nShading = ri.onb.w();
	const Vector3 trueGeomNormal = ri.HasTrueGeomSide() ? ri.UnflippedGeomNormal() : nShading;
	const Vector3& geomNRaw = ( Vector3Ops::SquaredModulus( trueGeomNormal ) > Scalar(1e-12) )
		? trueGeomNormal : nShading;
	const Vector3 geomN = ( Vector3Ops::Dot( geomNRaw, ri.ray.Dir() ) < 0 ) ? geomNRaw : -geomNRaw;
	const Vector3 throughSurface = -geomN;

	// The ordered indices of THIS crossing, hoisted so the DL-111
	// re-derivation below can rebuild both the direction and its Fresnel
	// at the same interface.
	Scalar Ni = 1.0, Nt = 1.0;

	// DL-345: a PROVABLY OPEN sheet is crossed by its FACE, not by the
	// stack (IORStackSeeding::ResolveOpenSheetCrossing has the ruling; the
	// caller's `bFromInside` already applied the same face test).
	std::unique_ptr<IORStack> pOpenSheetStack;
	IORStackSeeding::OpenSheetCrossing openSheet = { false, Scalar( 1 ), Scalar( 1 ) };
	if( ri.bProvablyNoInterior ) {
		pOpenSheetStack.reset( new IORStack( ior_stack ) );
		openSheet = IORStackSeeding::ResolveOpenSheetCrossing( ri, rIndex, *pOpenSheetStack, 0, nm );
	}

	if( bFromInside )
	{
		// Determine the exit IOR: the medium the ray enters after leaving
		// this object.  Pop the current object from a temporary copy of
		// the stack so that top() reveals the underlying medium's IOR.
		IORStack exitStack( pOpenSheetStack ? *pOpenSheetStack : ior_stack );
		if( !pOpenSheetStack ) {
			exitStack.pop();
		}
		Scalar exitIOR = exitStack.top();
		Ni = pOpenSheetStack ? openSheet.etaFrom : rIndex;
		Nt = exitIOR;

		if( Optics::CalculateRefractedRay( -ri.onb.w(), Ni, exitIOR, refracted ) ) {
			if( bAllocateStacks ) {
				dielectric.ior_stack = IORStackSeeding::NewTransmittedStack( ior_stack, pOpenSheetStack.get(), openSheet.etaFrom, false, rIndex );
			}
			if( arStack.nLayers > 0 ) {
				const Scalar cosI = fabs( Vector3Ops::Dot( ri.onb.w(), ri.ray.Dir() ) );
				const Scalar lam = ( nm > 0.0 ) ? nm : 550.0;
				ref = ARStackReflectance( arStack, /*fromInside*/ true, cosI, lam, Ni, exitIOR );
			} else {
				ref = Optics::CalculateDielectricReflectance( ri.ray.Dir(), refracted, -ri.onb.w(), Ni, exitIOR );
			}
		} else {
			// Total internal reflection
			ref = 1.0;
		}
	}
	else
	{
		Ni = pOpenSheetStack ? openSheet.etaFrom : ior_stack.top();
		Nt = rIndex;

		if( Optics::CalculateRefractedRay( ri.onb.w(), Ni, rIndex, refracted ) ) {
			if( arStack.nLayers > 0 ) {
				const Scalar cosI = fabs( Vector3Ops::Dot( ri.onb.w(), ri.ray.Dir() ) );
				const Scalar lam = ( nm > 0.0 ) ? nm : 550.0;
				ref = ARStackReflectance( arStack, /*fromInside*/ false, cosI, lam, Ni, rIndex );
			} else {
				ref = Optics::CalculateDielectricReflectance( ri.ray.Dir(), refracted, ri.onb.w(), Ni, rIndex );
			}
			if( bAllocateStacks ) {
				dielectric.ior_stack = IORStackSeeding::NewTransmittedStack( ior_stack, pOpenSheetStack.get(), openSheet.etaFrom, true, rIndex );
			}
		} else {
			ref = 1.0;
		}
	}

	// DL-111: the transmitted direction above was built from the SHADING
	// normal, and nothing yet says it actually crossed the surface -- while
	// `dielectric.ior_stack` has ALREADY been pushed (entry) or popped
	// (exit) to say it did.  A continuation that travels back out the side
	// it came from with the object pushed makes the NEXT hit on that object
	// read as an exit that was never legitimately entered: the DL-03 /
	// DL-45 / DL-68 misclassification, here at a delta lobe.
	//
	// THE DISPOSAL RULING (docs/DEBT_LEDGER.md has
	// the full derivation).  A delta Snell lobe has no distribution to
	// renormalize, so DL-68's clip does not apply; of the candidates --
	// mirroring the Snell result across the geometric plane, re-labelling
	// it as a reflection, dropping it with the energy accounted as loss,
	// or RE-DERIVING the refraction about the true geometric normal -- only
	// the last keeps the event a genuine refraction obeying Snell's law at
	// the true interface with the SAME eta (so a dispersion fan stays an
	// ordered fan), preserves the energy exactly, and CANNOT fail the gate:
	// a refraction about N always lands on the far side of N.  It is also
	// exactly the treatment this function already applies to its own
	// mandatory (TIR) reflection just below.  The Fresnel term is
	// recomputed at the same normal so direction and weight describe one
	// interface.
	//
	// Reachability -- CORRECTED by the review's P2-1; an earlier version of
	// this comment claimed refraction into a DENSER medium could never
	// reach this branch, and that is FALSE.  There are TWO reachable
	// families:
	//
	//   (1) Refraction into a RARER medium (an ordinary glass->air exit,
	//       or entry into a bubble: an `ior 1.0` object inside a glass
	//       block) with the shading tilt and the refracted deviation
	//       ADDING -- a grazing ray at a normal-perturbed silhouette.
	//       While `Dot(d, n_s) < 0` (the shading normal still opposes the
	//       incoming ray) this really is the only family, because a
	//       DENSER-medium refraction bends TOWARD the normal and so lands
	//       angularly BETWEEN the incoming ray and the shading normal's
	//       far side, both already inside the convex crossing half-space.
	//
	//   (2) ANY refraction, denser included, once the tilt carries the
	//       shading normal PAST the grazing incoming ray so that
	//       `Dot(d, n_s) > 0`.  That is the premise (1)'s argument
	//       silently assumes, and it is exactly what a bump / normal map
	//       or `GlintModifier` produces at a silhouette --
	//       `ReliefModifier` is explicitly NOT a horizon clamp.
	//       `Optics::CalculateRefractedRay` then flips the normal
	//       internally to restore its sign convention, so the refraction
	//       is built about `-n_s`, whose far side is the side the ray
	//       CAME FROM.  Closed form at geomN = +Z, an air->glass 1.5
	//       ENTRY arriving 89 deg off the geometric normal with the
	//       shading normal tilted 30 deg the OTHER way: the transmitted
	//       direction is (-0.911, 0, +0.412), above the surface.  Pre-fix
	//       this dropped BOTH lobes (the reflection is wrong-side too) and
	//       the SPF emitted nothing at all -- total energy 0.0000 instead
	//       of 1 at every one of nine such cells
	//       (tests/TransmissionPushGateTest.cpp sub-test 2c).
	//
	// So: ordinary glass ENTRY at a bump-mapped silhouette was 100%
	// broken pre-fix.  The branch is not narrow.
	if( ref < 1.0 && Vector3Ops::Dot( refracted, throughSurface ) <= 0 ) {
		Vector3 geomRefracted = ri.ray.Dir();
		if( Optics::CalculateRefractedRay( geomN, Ni, Nt, geomRefracted ) ) {
			refracted = geomRefracted;
			if( arStack.nLayers > 0 ) {
				const Scalar cosI = fabs( Vector3Ops::Dot( geomN, ri.ray.Dir() ) );
				const Scalar lam = ( nm > 0.0 ) ? nm : 550.0;
				ref = ARStackReflectance( arStack, bFromInside, cosI, lam, Ni, Nt );
			} else {
				ref = Optics::CalculateDielectricReflectance( ri.ray.Dir(), refracted, geomN, Ni, Nt );
			}
		} else {
			// The TRUE interface total-internally-reflects at this
			// incidence even though the tilted shading normal did not.
			// Mandatory reflection; the transmission lobe is not emitted
			// (the `ref < 1.0` gate below), and the reflection block
			// immediately following carries all the energy.
			//
			// `refracted` MUST be restored to the incoming direction here
			// (review P1-1).  It is currently holding the WRONG-SIDE
			// shading-normal Snell result -- that is what brought us into
			// this block -- and the `scattering` warp further down runs
			// UNCONDITIONALLY, so leaving it would hand
			// `GeometricUtilities::PerturbClipped` an axis outside its clip
			// half-space and fire its fail-loud precondition (a
			// global-lock console + file write) on the per-sample scatter
			// path.  Measured on the shipped
			// `scenes/Tests/SMS/sms_veach_egg_bumpmap.RISEscene` at
			// 400x400 / 4 spp: 89-98 such lines per render; 320/320 at
			// five (delta, tilt) exit cells in
			// tests/TransmissionPushGateTest.cpp sub-test 12.  Behaviour
			// was otherwise nil (`ref == 1` drops the lobe and the energy
			// still sums to 1), but the log write is not.
			//
			// `ri.ray.Dir()` is the value the two ORIGINAL TIR branches
			// above leave in place (`Optics::CalculateRefractedRay` does
			// not touch its in/out argument when it returns false), and it
			// satisfies the warp's precondition by construction:
			// `geomN` is ray-anchored, so
			// `Dot(ri.ray.Dir(), throughSurface) > 0` always.
			refracted = ri.ray.Dir();
			ref = 1.0;
		}
	}

	// reflect ray
	{
		// `Optics::CalculateReflectedRay` is sign-invariant in its normal
		// argument (r = d - 2 Dot(d,n) n), so the two branches differ only
		// in the IOR stack the reflection carries, not in the direction.
		//
		// REVIEW P3, worth stating because the DL-111 re-derivation above
		// made the two normals differ: this direction is the SHADING
		// mirror (`ri.onb.w()`), while after a re-derivation the `ref` it
		// is about to be weighted by was recomputed at the GEOMETRIC
		// normal.  That pairing is deliberate, and the alternatives are
		// worse:
		//   * `ref` must come from `geomN` in that case, because it is the
		//     Fresnel partner of a transmission that is now a refraction
		//     about `geomN` -- `ref` and `1-ref` have to describe ONE
		//     interface or they do not sum to the incident energy;
		//   * the DIRECTION is left at the shading mirror because that is
		//     what a bump / normal map is FOR (the perturbed highlight is
		//     the whole visual point of the map), and because the gate
		//     immediately below already re-derives it about `geomN`
		//     whenever the shading mirror is geometrically impossible --
		//     i.e. exactly where keeping it would be wrong.
		// So the split is: weight from the true interface, direction from
		// the shading frame unless the shading frame is invalid.  The
		// re-derivation branch below IS the one place both come from
		// `geomN`.
		if( bFromInside ) {
			if( bAllocateStacks ) {
				fresnel.ior_stack = new IORStack( ior_stack );
				GlobalLog()->PrintNew( fresnel.ior_stack, __FILE__, __LINE__, "ior stack" );
			}
			fresnel.ray = Ray( ri.ptIntersection, Optics::CalculateReflectedRay( ri.ray.Dir(), ri.onb.w() ) );
		} else {
			fresnel.ray = Ray( ri.ptIntersection, Optics::CalculateReflectedRay( ri.ray.Dir(), -ri.onb.w() ) );
		}
	}

	if( Vector3Ops::Dot( fresnel.ray.Dir(), geomN ) <= 0 ) {
		// DL-111, reflection half of the same disposal ruling.  This
		// re-derivation used to be reserved for a MANDATORY (TIR)
		// reflection, and every other wrong-side reflection was DROPPED --
		// deterministic energy loss that grows with the shading tilt and
		// that the transmission channel does not pick up, since `ref` is
		// simply never paid to anything.  A delta reflection has no
		// distribution to renormalize either, so the same answer applies:
		// re-derive about the TRUE geometric normal, which is the coarse
		// form of the "clamp the shading normal so the reflection stays
		// valid" rule production renderers apply (Cycles'
		// `ensure_valid_reflection`).
		//
		// Guaranteed to satisfy the gate, so no re-check is needed: for a
		// ray arriving against geomN,
		// dot(reflect(d,geomN), geomN) = -dot(d,geomN) > 0, and geomN is
		// ray-anchored by construction above so dot(d,geomN) < 0 always
		// (up to the measure-zero exact-tangent boundary).
		fresnel.ray.SetDir( Optics::CalculateReflectedRay( ri.ray.Dir(), geomN ) );
	}

	// refracted ray
	{
		dielectric.ray = Ray( ri.ptIntersection, refracted );

		Scalar alpha = 0;

		if( bHG ) {
			if( scatfunc<1 ) {
				const Scalar& g = scatfunc;
				const Scalar inner = (1.0 - g*g) / (1 - g + 2*g*random.x);
				alpha = acos( (1/(2.0*g)) * (1 + g*g - inner*inner) );
			}
		} else {
			if( scatfunc < 1000000.0 ) {
				alpha = acos( pow(random.x, 1.0 / (scatfunc+1.0)) );
			}
		}

		// Use the warping function for a Phong based PDF.
		//
		// DL-111: this warp is the one NON-delta part of the lobe, and
		// DL-68's construction applies to it verbatim.  Whether `alpha`
		// came from the Henyey-Greenstein inverse CDF or the Phong
		// `cos^N` one, the warp is UNIFORM IN AZIMUTH about the Snell
		// axis at fixed `alpha`, and the crossing constraint is a plane
		// through the origin -- so the clipped conditional is still
		// uniform in azimuth, and drawing it on the valid ARC instead of
		// the full circle is EXACT, costs the same single canonical
		// number `random.y`, and renormalizes the clipped-away energy
		// into the valid region rather than dropping it.  Without it a
		// wide `scattering` widens the wrong-side set on its own, with no
		// grazing silhouette needed: measured pre-fix on a closed
		// analytic entry at `scattering 1`, 9/4075 wrong-side pushes at
		// 15 deg of tilt rising to 663/3572 at 89 deg, and at
		// `scattering 0` (the documented "maximally diffuse
		// transmission") 119/3878 to 1065/3123.
		//
		// The precondition (`Dot(axis, throughSurface) >= 0`) holds on
		// every path into here, and the block runs UNCONDITIONALLY --
		// including when the lobe is about to be dropped -- so all THREE
		// paths matter:
		//
		//   * the re-derivation above SUCCEEDED (`ref < 1`): `refracted`
		//     is a refraction about the ray-anchored `geomN`, which lands
		//     on `throughSurface` by construction;
		//   * the shading-normal Snell SUCCEEDED and was already on the
		//     right side: the re-derivation block was skipped and the
		//     value satisfies the same test it was just checked against;
		//   * any TIR (either of the two original branches, or the
		//     re-derivation's own fallback -- review P1-1): every one of
		//     them leaves `refracted == ri.ray.Dir()`, and
		//     `Dot(ri.ray.Dir(), throughSurface) > 0` holds because
		//     `geomN` is ray-anchored.
		if( alpha > 0 && alpha < PI_OV_TWO ) {
			dielectric.ray.SetDir(GeometricUtilities::PerturbClipped(
				dielectric.ray.Dir(),
				alpha,
				throughSurface,
				random.y
				));
		}

		// DL-111: the crossing test, against the ray-anchored GEOMETRIC
		// normal.  This replaces a test against `ri.onb.w()` -- the
		// SHADING normal, the very quantity a bump map or glint tilts --
		// which both admitted directions that never crossed and rejected
		// directions that did.  Both branches above now guarantee this
		// holds, so it is a defensive net for the measure-zero
		// exact-tangent boundary of the clipped arc rather than a live
		// rejection path.
		if( Vector3Ops::Dot( dielectric.ray.Dir(), throughSurface ) <= 0 ) {
			bDielectric = false;
		}
	}

	return ref;
}


void DielectricSPF::DoSingleRGBComponent(
	 const RayIntersectionGeometric& ri,						///< [in] Geometric intersection details for point of intersection
	 const Point2& random,										///< [in] Two canonical random numbers
	 ScatteredRayContainer& scattered,							///< [out] The list of scattered rays from the surface
	 const IORStack& ior_stack,							///< [in] Index of refraction stack
	 const int oneofthree,
	 const Scalar newIOR,
	 const Scalar scattering,
	 const Scalar cosine,
	  const Scalar nm
	 ) const
{
	ScatteredRay dielectric;
	ScatteredRay fresnel;

	bool		bFromInside = false;

	// Use the IOR stack as the authoritative source for inside/outside
	// determination when available. The stack tracks which objects a ray
	// is currently inside, so if this object is in the stack we must be
	// exiting. This is more robust than the normal-based cosine test at
	// grazing angles where numerical precision can give wrong results.
	// DL-345: EXCEPT on a provably open sheet, which is crossed by its
	// FACE (IORStackSeeding::ResolveOpenSheetCrossing has the ruling).
	if( ri.bProvablyNoInterior ? IORStackSeeding::OpenSheetBackFace( ri ) : ior_stack.containsCurrent() ) {
		// We are coming from the inside of the object
		const Scalar distance = Vector3Ops::Magnitude( Vector3Ops::mkVector3(ri.ray.origin, ri.ptIntersection) );
		bFromInside = true;

		const ScalarTriple tauVals = pTau->GetValuesAt( ri );
		if( oneofthree ) {
			dielectric.kray[oneofthree-1] = pow( tauVals.v[oneofthree-1], distance );
		} else {
			dielectric.kray = RISEPel(
				pow( tauVals.v[0], distance ),
				pow( tauVals.v[1], distance ),
				pow( tauVals.v[2], distance ) );
		}
	} else {
		if( oneofthree ) {
			dielectric.kray[oneofthree-1] = 1.0;
		} else {
			dielectric.kray = RISEPel(1.0,1.0,1.0);
		}
	}

	bool bDielectric, bFresnel;
	Scalar ref = GenerateScatteredRay( dielectric, fresnel, bDielectric, bFresnel, bFromInside, ri, random, scattering, newIOR, nm, ior_stack );

	// NO eta^2 HERE, DELIBERATELY (debt 30).  The transmission lobe below
	// carries only Fresnel (1-ref) and Beer's-law tau^distance.  Radiance
	// is not invariant across the interface -- L/n^2 is -- but whether the
	// (eta_before/eta_after)^2 factor applies depends on whether the walk
	// consuming this ray carries RADIANCE (camera-rooted: apply) or
	// IMPORTANCE / FLUX (light subpath, photon tracer: do not), and an SPF
	// cannot know which.  The factor therefore lives at the consumer,
	// which reads it off `dielectric.ior_stack` (pushed / popped just above
	// in GenerateScatteredRay) via RISE::RadianceEtaScale -- see the
	// contract on ScatteredRay::kray in Interfaces/ISPF.h and the site
	// table in docs/REFRACTIVE_RADIANCE_SCALING.md.
	if( bDielectric && ref < 1.0 ) {
		if( oneofthree ) {
			dielectric.kray[oneofthree-1] = dielectric.kray[oneofthree-1] * (1.0-ref);
		} else {
			dielectric.kray = dielectric.kray * (1.0-ref);
		}

		scattered.AddScatteredRay( dielectric );
	}

	if( bFresnel ) {
		if( oneofthree ) {
			fresnel.kray[oneofthree-1] = ref;
		} else {
			fresnel.kray = RISEPel(ref,ref,ref);
		}

		scattered.AddScatteredRay( fresnel );
	}
}


void DielectricSPF::Scatter( 
	const RayIntersectionGeometric& ri,							///< [in] Geometric intersection details for point of intersection
	ISampler& sampler,				///< [in] Sampler
	ScatteredRayContainer& scattered,							///< [out] The list of scattered rays from the surface
	const IORStack& ior_stack								///< [in] Index of refraction stack
	) const
{
	Scalar		cosine = -Vector3Ops::Dot(ri.onb.w(), ri.ray.Dir());

	// IOR + scattering coefficient are now physical scalars carried by
	// `IScalarPainter`.  Dispersion is detected via the painter's own
	// static-property report (HasPerChannelVariation) — no FP fuzzy
	// compare needed.  `tau`'s per-channel variation is irrelevant to
	// the disperse-vs-uniform path branch; only ior and scat trigger
	// the per-channel scatter loop.
	const ScalarTriple iorVals  = pRIndex->GetValuesAt( ri );
	const ScalarTriple scatVals = pScat->GetValuesAt( ri );
	const bool disperse =
		pRIndex->HasPerChannelVariation() ||
		pScat->HasPerChannelVariation() ||
		( arStack.nLayers > 0 );

	if( !disperse ) {
		// No dispersion
		// Draws hoisted: argument evaluation order is unspecified (Clang L->R, MSVC R->L).
		const Scalar xiU = sampler.Get1D();
		const Scalar xiV = sampler.Get1D();
		DoSingleRGBComponent( ri, Point2(xiU,xiV), scattered, ior_stack, false, iorVals.v[0], scatVals.v[0], cosine, -1.0 );
	} else {
		// We have dispersion, so we must process each component seperately.
		// The per-channel representative wavelengths (used here for the
		// AR-coating reflectance on the RGB preview path) are the SHARED
		// `ScalarPainterRGB::kChannelNM` -- the same three an
		// `IScalarPainter` samples its curve at to build the `iorVals`
		// triple this loop is refracting against (DL-29).  They used to
		// be a private `kARChannelNM` copy here; keeping one array means
		// the painter's triple and this loop can never describe two
		// different sets of wavelengths.
		const Scalar ptrandU = sampler.Get1D();
		const Scalar ptrandV = sampler.Get1D();
		Point2 ptrand( ptrandU, ptrandV );
		for( int i=0; i<3; i++ ) {
			DoSingleRGBComponent( ri, ptrand, scattered, ior_stack, i+1, iorVals.v[i], scatVals.v[i], cosine, ScalarPainterRGB::kChannelNM[i] );
		}
	}
}

void DielectricSPF::ScatterNM( 
	const RayIntersectionGeometric& ri,							///< [in] Geometric intersection details for point of intersection
	ISampler& sampler,				///< [in] Sampler
	const Scalar nm,											///< [in] Wavelength the material is to consider (only used for spectral processing)
	ScatteredRayContainer& scattered,							///< [out] The list of scattered rays from the surface
	const IORStack& ior_stack								///< [in] Index of refraction stack
	) const
{
	ScatteredRay dielectric;
	ScatteredRay fresnel;

	bool		bFromInside = false;

	// Use the IOR stack as the authoritative source for inside/outside
	// determination when available (see DoSingleRGBComponent for details;
	// DL-345: a provably open sheet is crossed by its face)
	if( ri.bProvablyNoInterior ? IORStackSeeding::OpenSheetBackFace( ri ) : ior_stack.containsCurrent() ) {
		// We are coming from the inside of the object
		const Scalar distance = Vector3Ops::Magnitude( Vector3Ops::mkVector3(ri.ray.origin, ri.ptIntersection) );
		bFromInside = true;

		dielectric.krayNM = pow( pTau->GetValueAtNM( ri, nm ), distance );
	} else {
		dielectric.krayNM = 1.0;
	}

	bool bDielectric, bFresnel;
	const Scalar refU = sampler.Get1D();
	const Scalar refV = sampler.Get1D();
	const Scalar ref = GenerateScatteredRay( dielectric, fresnel, bDielectric, bFresnel, bFromInside, ri, Point2(refU,refV), pScat->GetValueAtNM( ri, nm ), pRIndex->GetValueAtNM( ri, nm ), nm, ior_stack );

	// No eta^2 on krayNM either -- same contract as the Pel twin above.
	// The per-wavelength IOR is already in the stack this ray carries
	// (`pRIndex->GetValueAtNM` was pushed by GenerateScatteredRay), so a
	// dispersive medium gets its own factor at the consumer for free.
	if( bDielectric && ref < 1.0 ) {
		dielectric.krayNM = dielectric.krayNM * (1.0-ref);
		scattered.AddScatteredRay( dielectric );
	}

	if( bFresnel && ref ) {
		fresnel.krayNM = ref;
		scattered.AddScatteredRay( fresnel );
	}
}

Scalar DielectricSPF::Pdf(
	const RayIntersectionGeometric& ri,
	const Vector3& wo,
	const IORStack& ior_stack
	) const
{
	return 0;
}

Scalar DielectricSPF::PdfNM(
	const RayIntersectionGeometric& ri,
	const Vector3& wo,
	const Scalar nm,
	const IORStack& ior_stack
	) const
{
	return 0;
}

// DL-297 / DL-406.  The `scattering` warp of the delta-tagged transmission,
// as a law and a density the composite's layered evaluator can connect
// through (ISPF has the contract).  Everything below is read off
// GenerateScatteredRay's own sampler:
//
//   * Phong (`hg` false): alpha = acos(u^(1/(N+1))), always perturbed while
//     N < 1e6 (the delta pass-through convention).
//   * Henyey-Greenstein (`hg` true, g = scattering): alpha from the HG
//     inverse CDF while g < 1; the perturbation runs ONLY for
//     alpha < PI/2, so every draw with cos(alpha) <= 0 leaves exactly on
//     the Snell axis -- a delta part of weight F_HG(0).  g == 0 makes the
//     sampler's 1/(2g) non-finite, alpha NaN and the perturbation never
//     run: an ideal delta, reported as none; g <= -1 is not a
//     distribution (none, as before DL-406).
//   * The RGB pipe's dispersive / per-channel loop (DoSingleRGBComponent
//     per channel, one shared random pair) emits one transmission per
//     channel with that channel's ior, scattering and AR wavelength.
bool DielectricSPF::ResolveWarpChannel(
	const RayIntersectionGeometric& ri,
	const Scalar nm,
	const int channel,
	Scalar& scat,
	Scalar& rIndex,
	Scalar& lam
	) const
{
	if( nm > 0 ) {
		scat = pScat->GetValueAtNM( ri, nm );
		rIndex = pRIndex->GetValueAtNM( ri, nm );
		lam = nm;
		return true;
	}
	if( !DeltaTransmissionWarpIsPerChannel( ri ) ) {
		// One transmission for every channel: Scatter reads channel 0
		// (`iorVals.v[0]`, `scatVals.v[0]`, nm -1).
		scat = pScat->GetValuesAt( ri ).v[0];
		rIndex = pRIndex->GetValuesAt( ri ).v[0];
		lam = -1.0;
		return true;
	}
	if( channel < 0 || channel > 2 ) {
		return false;
	}
	scat = pScat->GetValuesAt( ri ).v[channel];
	rIndex = pRIndex->GetValuesAt( ri ).v[channel];
	lam = ScalarPainterRGB::kChannelNM[channel];
	return true;
}

bool DielectricSPF::DeltaTransmissionWarpIsPerChannel(
	const RayIntersectionGeometric& /*ri*/
	) const
{
	// Exactly Scatter's `disperse` test.
	return pRIndex->HasPerChannelVariation() || pScat->HasPerChannelVariation() || arStack.nLayers > 0;
}

DeltaTransmissionWarpLaw DielectricSPF::DeltaTransmissionWarp(
	const RayIntersectionGeometric& ri,
	const Scalar nm,
	const int channel
	) const
{
	Scalar v = 0, rIndex = 1, lam = -1;
	if( !ResolveWarpChannel( ri, nm, channel, v, rIndex, lam ) ) {
		return DeltaTransmissionWarpLaw();
	}
	if( bHG ) {
		if( v < Scalar( 1 ) && v > Scalar( -1 ) && v != Scalar( 0 ) ) {
			return DeltaTransmissionWarpLaw( DeltaTransmissionWarpLaw::eHenyeyGreenstein, v );
		}
		return DeltaTransmissionWarpLaw();
	}
	// `cos^N` is a density for any N > -1.
	if( v < 1000000.0 && v > Scalar( -1 ) ) {
		return DeltaTransmissionWarpLaw( DeltaTransmissionWarpLaw::ePhong, v );
	}
	return DeltaTransmissionWarpLaw();
}

Scalar DielectricSPF::DeltaTransmissionWarpPdf(
	const RayIntersectionGeometric& ri,
	const Vector3& w,
	const Scalar nm,
	const IORStack& ior_stack,
	const int channel
	) const
{
	Scalar scat = 0, rIndex = 1, lam = -1;
	if( !ResolveWarpChannel( ri, nm, channel, scat, rIndex, lam ) ) {
		return 0;
	}
	const DeltaTransmissionWarpLaw law = DeltaTransmissionWarp( ri, nm, channel );
	if( !law.IsWarped() ) {
		return 0;
	}

	// The warp's AXIS is the transmitted direction GenerateScatteredRay
	// builds before it perturbs (Snell about the shading normal, re-derived
	// about the true surface when that is wrong-side -- DL-111).  Running
	// it with a `scattering` that draws `alpha == 0` (1 for HG, 1e6 for
	// Phong: the sampler's own no-warp values) leaves the direction
	// unperturbed, so the returned direction IS that axis and every branch
	// of the real sampler is reused rather than re-implemented.
	const bool bFromInside = ri.bProvablyNoInterior ? IORStackSeeding::OpenSheetBackFace( ri ) : ior_stack.containsCurrent();
	ScatteredRay dielectric;
	ScatteredRay fresnel;
	bool bDielectric = false, bFresnel = false;
	const Scalar noWarp = bHG ? Scalar( 1 ) : Scalar( 1000000.0 );
	const Scalar ref = GenerateScatteredRay( dielectric, fresnel, bDielectric, bFresnel, bFromInside, ri, Point2( 1.0, 0.5 ), noWarp, rIndex, lam, ior_stack, false );
	if( !bDielectric || !( ref < 1.0 ) ) {
		return 0;
	}
	const Vector3 axis = Vector3Ops::Normalize( dielectric.ray.Dir() );

	// The clip half-space, built exactly as GenerateScatteredRay builds it.
	const Vector3 nShading = ri.onb.w();
	const Vector3 trueGeomNormal = ri.HasTrueGeomSide() ? ri.UnflippedGeomNormal() : nShading;
	const Vector3& geomNRaw = ( Vector3Ops::SquaredModulus( trueGeomNormal ) > Scalar(1e-12) )
		? trueGeomNormal : nShading;
	const Vector3 geomN = ( Vector3Ops::Dot( geomNRaw, ri.ray.Dir() ) < 0 ) ? geomNRaw : -geomNRaw;
	const Vector3 throughSurface = -geomN;

	const Vector3 wn = Vector3Ops::Normalize( w );
	if( !( Vector3Ops::Dot( wn, throughSurface ) > 0 ) ) {
		return 0;
	}
	const Scalar c = Vector3Ops::Dot( wn, axis );
	if( !( c > 0 ) ) {
		return 0;
	}
	// The azimuth is drawn uniformly on the valid arc of half-width `half`
	// at this polar angle (GeometricUtilities::PerturbClipped -- the SAME
	// arc math the sampler used, so the density cannot drift from it).
	Scalar half = PI;
	const Scalar down = acos( r_min( Scalar( 1 ), c ) );
	if( down > 0 ) {
		GeometricUtilities::PerturbClipped( axis, down, throughSurface, Scalar( 0.5 ), &half );
	}
	if( !( half > 0 ) ) {
		return 0;
	}
	return law.PolarDensity( r_min( Scalar( 1 ), c ) ) / ( Scalar( 2 ) * half );
}

//////////////////////////////////////////////////////////////////////
// Phase-B Continuation Closures for DielectricMaterial (Pel & NM)
//////////////////////////////////////////////////////////////////////
namespace
{
	inline bool DielFiniteNonnegative( const Scalar v )
	{
		return RISE::IsFiniteDouble( v ) && v >= Scalar( 0 );
	}

	inline bool DielFinitePositive( const Scalar v )
	{
		return RISE::IsFiniteDouble( v ) && v > Scalar( 0 );
	}

	inline Scalar DielMaxComp( const RISEPel& v )
	{
		return r_max( v[0], r_max( v[1], v[2] ) );
	}

	inline Scalar DielMaxComp( const Scalar v )
	{
		return std::fabs( v );
	}

	inline RISEPel DielMulScalar( const RISEPel& v, const Scalar s )
	{
		return v * s;
	}

	inline Scalar DielMulScalar( const Scalar v, const Scalar s )
	{
		return v * s;
	}

	template<class Value>
	struct DielectricLobeEntry
	{
		unsigned int lobe;
		ScatteredRay::ScatRayType type;
		Vector3 direction;
		Value kray;
		Scalar selectionWeight;
		Scalar etaScale;
		Scalar scat;
		bool bHG;
		bool hasTransition;
		std::shared_ptr<IORStack> nextIORStack;
	};

	template<class Value, class SampleType>
	class DielectricClosureBase
	{
	protected:
		Point3 ptIntersection;
		Vector3 throughSurface;
		ContinuationPathState pathState;
		DielectricLobeEntry<Value> entries[6];
		unsigned int entryCount;
		Scalar glossyMass;
		Scalar transmissionMass;

		DielectricClosureBase(
			const Point3& pt, const Vector3& throughSurf,
			const ContinuationPathState& ps,
			const DielectricLobeEntry<Value>* list,
			const unsigned int count ) :
			ptIntersection( pt ), throughSurface( throughSurf ),
			pathState( ps ), entryCount( count ),
			glossyMass( 0 ), transmissionMass( 0 )
		{
			for( unsigned int i = 0; i < count; ++i ) {
				entries[i] = list[i];
				if( list[i].lobe == eContinuationLobeGlossy ) glossyMass += list[i].selectionWeight;
				else if( list[i].lobe == eContinuationLobeTransmission ) transmissionMass += list[i].selectionWeight;
			}
		}

		unsigned int LobeMask() const
		{
			unsigned int mask = 0;
			if( glossyMass > Scalar( 0 ) ) mask |= eContinuationLobeGlossy;
			if( transmissionMass > Scalar( 0 ) ) mask |= eContinuationLobeTransmission;
			return mask;
		}

		Scalar LobeMass( const unsigned int lobe ) const
		{
			if( lobe == eContinuationLobeGlossy ) return glossyMass;
			if( lobe == eContinuationLobeTransmission ) return transmissionMass;
			return Scalar( 0 );
		}

		bool SampleImpl(
			const unsigned int mask, Scalar xiLobe, const Point2& xiDirection,
			const Scalar xiRoulette, const bool applyRoulette,
			SampleType& sample ) const
		{
			sample = SampleType();
			Scalar total = Scalar( 0 );
			for( unsigned int i = 0; i < entryCount; ++i ) {
				if( ( mask & entries[i].lobe ) != 0u && entries[i].selectionWeight > Scalar( 0 ) ) {
					total += entries[i].selectionWeight;
				}
			}
			if( !( total > Scalar( 0 ) ) || !RISE::IsFiniteDouble( total ) ) return false;

			if( !( xiLobe >= Scalar( 0 ) ) ) xiLobe = Scalar( 0 );
			if( xiLobe >= Scalar( 1 ) ) xiLobe = std::nextafter( Scalar( 1 ), Scalar( 0 ) );
			Scalar u = xiLobe * total;
			int chosen = -1;
			int lastPos = -1;
			for( unsigned int i = 0; i < entryCount; ++i ) {
				if( ( mask & entries[i].lobe ) == 0u || !( entries[i].selectionWeight > Scalar( 0 ) ) ) continue;
				lastPos = static_cast<int>( i );
				if( u < entries[i].selectionWeight ) {
					chosen = static_cast<int>( i );
					break;
				}
				u -= entries[i].selectionWeight;
			}
			if( chosen < 0 ) chosen = lastPos;
			if( chosen < 0 ) return false;

			const DielectricLobeEntry<Value>& e = entries[chosen];
			const Scalar selectProb = e.selectionWeight / total;

			Vector3 dir = e.direction;
			bool valid = true;
			if( e.lobe == eContinuationLobeTransmission ) {
				Scalar alpha = Scalar( 0 );
				if( e.bHG ) {
					// Guard g == 0 explicitly ([P1 #19]): 1/(2g) is NaN -> pure delta.
					if( e.scat < Scalar( 1 ) && e.scat != Scalar( 0 ) ) {
						const Scalar g = e.scat;
						const Scalar inner = ( Scalar( 1 ) - g * g ) / ( Scalar( 1 ) - g + Scalar( 2 ) * g * xiDirection.x );
						const Scalar cosA = r_min( Scalar( 1 ), r_max( Scalar( -1 ),
							( Scalar( 1 ) / ( Scalar( 2 ) * g ) ) * ( Scalar( 1 ) + g * g - inner * inner ) ) );
						alpha = acos( cosA );
					}
				} else {
					if( e.scat < Scalar( 1000000.0 ) ) {
						alpha = acos( pow( r_max( Scalar( 0 ), xiDirection.x ), Scalar( 1 ) / ( e.scat + Scalar( 1 ) ) ) );
					}
				}
				if( alpha > Scalar( 0 ) && alpha < PI_OV_TWO ) {
					dir = GeometricUtilities::PerturbClipped( dir, alpha, throughSurface, xiDirection.y );
				}
				if( Vector3Ops::Dot( dir, throughSurface ) <= Scalar( 0 ) ) {
					valid = false;
				}
			}

			sample.lobe = e.lobe;
			sample.type = e.type;
			sample.singular = true;
			sample.pdf = Scalar( 0 );
			sample.reachPdf = Scalar( 0 );
			sample.ray = Ray( ptIntersection, dir );
			sample.horizonPassed = valid;
			if( !valid ) return true;

			sample.throughput = DielMulScalar( e.kray, e.etaScale / selectProb );
			const Scalar mag = DielMaxComp( sample.throughput );
			if( !RISE::IsFiniteDouble( mag ) || !( mag > Scalar( 0 ) ) ) {
				sample.survivalProbability = Scalar( 0 );
				sample.rouletteSurvived = false;
				return true;
			}
			if( applyRoulette && pathState.pathDepth >= pathState.rrMinDepth ) {
				const Scalar denom = r_max( pathState.importance, pathState.rrThreshold );
				sample.survivalProbability = ( RISE::IsFiniteDouble( denom ) && denom > Scalar( 0 ) )
					? r_min( Scalar( 1 ), pathState.importance * mag / denom )
					: Scalar( 0 );
			} else {
				sample.survivalProbability = Scalar( 1 );
			}
			sample.rouletteSurvived = sample.survivalProbability > Scalar( 0 ) &&
				( !applyRoulette || xiRoulette < sample.survivalProbability );
			if( sample.rouletteSurvived && applyRoulette && sample.survivalProbability < Scalar( 1 ) ) {
				sample.throughput = DielMulScalar( sample.throughput, Scalar( 1 ) / sample.survivalProbability );
			}
			sample.hasIORStackTransition = e.hasTransition;
			sample.nextIORStack = e.nextIORStack;
			return true;
		}
	};

	class DielectricPelClosure final :
		public virtual IContinuationClosurePel,
		public virtual Reference,
		private DielectricClosureBase<RISEPel, ContinuationSamplePel>
	{
	public:
		DielectricPelClosure(
			const Point3& pt, const Vector3& throughSurf,
			const ContinuationPathState& ps,
			const DielectricLobeEntry<RISEPel>* list,
			const unsigned int count ) :
			DielectricClosureBase<RISEPel, ContinuationSamplePel>( pt, throughSurf, ps, list, count ) {}
		unsigned int GetLobeMask() const override { return LobeMask(); }
		Scalar GetSelectionMass( unsigned int lobe ) const override { return LobeMass( lobe ); }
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

	class DielectricNMClosure final :
		public virtual IContinuationClosureNM,
		public virtual Reference,
		private DielectricClosureBase<Scalar, ContinuationSampleNM>
	{
	public:
		DielectricNMClosure(
			const Point3& pt, const Vector3& throughSurf,
			const ContinuationPathState& ps,
			const DielectricLobeEntry<Scalar>* list,
			const unsigned int count ) :
			DielectricClosureBase<Scalar, ContinuationSampleNM>( pt, throughSurf, ps, list, count ) {}
		unsigned int GetLobeMask() const override { return LobeMask(); }
		Scalar GetSelectionMass( unsigned int lobe ) const override { return LobeMass( lobe ); }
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

	bool ValidateDielectricARAndStack(
		const DielectricSPF& spf, const RayIntersectionGeometric& ri,
		const IORStack& iorStack, const bool bFromInside )
	{
		if( !DielFinitePositive( iorStack.top() ) ) return false;
		if( bFromInside && !ri.bProvablyNoInterior ) {
			IORStack exitStack( iorStack );
			exitStack.pop();
			if( !DielFinitePositive( exitStack.top() ) ) return false;
		}
		const int nLayers = spf.GetARLayerCount();
		const Scalar* arN = spf.GetARLayerN();
		const Scalar* arK = spf.GetARLayerK();
		const Scalar* arT = spf.GetARLayerT();
		for( int i = 0; i < nLayers; ++i ) {
			if( !DielFinitePositive( arN[i] ) || !DielFiniteNonnegative( arK[i] ) ||
				!DielFiniteNonnegative( arT[i] ) ) return false;
		}
		return true;
	}

	bool ValidateDielectricScat( const bool bHG, const Scalar scat )
	{
		if( !RISE::IsFiniteDouble( scat ) ) return false;
		return bHG ? ( scat > Scalar( -1 ) && scat <= Scalar( 1 ) ) : ( scat >= Scalar( 0 ) );
	}

	Vector3 ComputeDielectricThroughSurface( const RayIntersectionGeometric& ri )
	{
		const Vector3 nShading = ri.onb.w();
		const Vector3 trueGeomNormal = ri.HasTrueGeomSide() ? ri.UnflippedGeomNormal() : nShading;
		const Vector3& geomNRaw = ( Vector3Ops::SquaredModulus( trueGeomNormal ) > Scalar( 1e-12 ) )
			? trueGeomNormal : nShading;
		const Vector3 geomN = ( Vector3Ops::Dot( geomNRaw, ri.ray.Dir() ) < Scalar( 0 ) ) ? geomNRaw : -geomNRaw;
		return -geomN;
	}
}

const IContinuationClosurePel* RISE::Implementation::CreateDielectricContinuationClosurePel(
	const DielectricSPF& spf, const RayIntersectionGeometric& ri,
	const IORStack& iorStack, const ContinuationPathState& pathState )
{
	const bool bFromInside = ri.bProvablyNoInterior
		? IORStackSeeding::OpenSheetBackFace( ri ) : iorStack.containsCurrent();
	if( !ValidateDielectricARAndStack( spf, ri, iorStack, bFromInside ) ) return 0;

	const ScalarTriple tauVals  = spf.GetTransmittance().GetValuesAt( ri );
	const ScalarTriple iorVals  = spf.GetIOR().GetValuesAt( ri );
	const ScalarTriple scatVals = spf.GetScattering().GetValuesAt( ri );
	const bool bHG = spf.GetHG();
	for( int c = 0; c < 3; ++c ) {
		if( !DielFiniteNonnegative( tauVals.v[c] ) ||
			!DielFinitePositive( iorVals.v[c] ) ||
			!ValidateDielectricScat( bHG, scatVals.v[c] ) ) return 0;
	}

	const bool disperse =
		spf.GetIOR().HasPerChannelVariation() ||
		spf.GetScattering().HasPerChannelVariation() ||
		( spf.GetARLayerCount() > 0 );
	const Scalar distance = bFromInside
		? Vector3Ops::Magnitude( Vector3Ops::mkVector3( ri.ray.origin, ri.ptIntersection ) )
		: Scalar( 0 );
	const Scalar noWarp = bHG ? Scalar( 1 ) : Scalar( 1000000.0 );
	const Vector3 throughSurface = ComputeDielectricThroughSurface( ri );

	DielectricLobeEntry<RISEPel> list[6];
	unsigned int count = 0;

	const int loopCount = disperse ? 3 : 1;
	for( int c = 0; c < loopCount; ++c ) {
		ScatteredRay dielectric, fresnel;
		bool bDielectric = false, bFresnel = false;
		const Scalar lam = disperse ? ScalarPainterRGB::kChannelNM[c] : Scalar( -1 );
		const Scalar ref = spf.GenerateScatteredRay(
			dielectric, fresnel, bDielectric, bFresnel, bFromInside,
			ri, Point2( Scalar( 1 ), Scalar( 0.5 ) ), noWarp, iorVals.v[c], lam, iorStack, true );

		if( bDielectric && ref < Scalar( 1 ) ) {
			RISEPel k( 0, 0, 0 );
			if( disperse ) {
				const Scalar beer = bFromInside ? pow( tauVals.v[c], distance ) : Scalar( 1 );
				k[c] = beer * ( Scalar( 1 ) - ref );
			} else {
				const RISEPel beer = bFromInside
					? RISEPel( pow( tauVals.v[0], distance ), pow( tauVals.v[1], distance ), pow( tauVals.v[2], distance ) )
					: RISEPel( 1, 1, 1 );
				k = beer * ( Scalar( 1 ) - ref );
			}
			const Scalar w = DielMaxComp( k );
			if( w > Scalar( 0 ) && count < 6 ) {
				DielectricLobeEntry<RISEPel>& e = list[count++];
				e.lobe = eContinuationLobeTransmission;
				e.type = ScatteredRay::eRayRefraction;
				e.direction = Vector3Ops::Normalize( dielectric.ray.Dir() );
				e.kray = k;
				e.selectionWeight = w;
				e.etaScale = RadianceEtaScale( iorStack, dielectric.ior_stack );
				e.scat = scatVals.v[c];
				e.bHG = bHG;
				e.hasTransition = ( dielectric.ior_stack != 0 );
				if( dielectric.ior_stack ) {
					e.nextIORStack = std::make_shared<IORStack>( *dielectric.ior_stack );
				}
			}
		}
		if( bFresnel && ref > Scalar( 0 ) ) {
			RISEPel k( 0, 0, 0 );
			if( disperse ) k[c] = ref;
			else k = RISEPel( ref, ref, ref );
			const Scalar w = DielMaxComp( k );
			if( w > Scalar( 0 ) && count < 6 ) {
				DielectricLobeEntry<RISEPel>& e = list[count++];
				e.lobe = eContinuationLobeGlossy;
				e.type = ScatteredRay::eRayReflection;
				e.direction = Vector3Ops::Normalize( fresnel.ray.Dir() );
				e.kray = k;
				e.selectionWeight = w;
				e.etaScale = Scalar( 1 );
				e.scat = noWarp;
				e.bHG = bHG;
				e.hasTransition = false;
			}
		}
	}

	if( count == 0 ) return CreateNullContinuationClosurePel();
	return new DielectricPelClosure( ri.ptIntersection, throughSurface, pathState, list, count );
}

const IContinuationClosureNM* RISE::Implementation::CreateDielectricContinuationClosureNM(
	const DielectricSPF& spf, const RayIntersectionGeometric& ri,
	const IORStack& iorStack, const Scalar nm,
	const ContinuationPathState& pathState )
{
	const bool bFromInside = ri.bProvablyNoInterior
		? IORStackSeeding::OpenSheetBackFace( ri ) : iorStack.containsCurrent();
	if( !ValidateDielectricARAndStack( spf, ri, iorStack, bFromInside ) ) return 0;

	const Scalar tauVal  = spf.GetTransmittance().GetValueAtNM( ri, nm );
	const Scalar iorVal  = spf.GetIOR().GetValueAtNM( ri, nm );
	const Scalar scatVal = spf.GetScattering().GetValueAtNM( ri, nm );
	const bool bHG = spf.GetHG();
	if( !DielFiniteNonnegative( tauVal ) ||
		!DielFinitePositive( iorVal ) ||
		!ValidateDielectricScat( bHG, scatVal ) ) return 0;

	const Scalar distance = bFromInside
		? Vector3Ops::Magnitude( Vector3Ops::mkVector3( ri.ray.origin, ri.ptIntersection ) )
		: Scalar( 0 );
	const Scalar noWarp = bHG ? Scalar( 1 ) : Scalar( 1000000.0 );
	const Vector3 throughSurface = ComputeDielectricThroughSurface( ri );

	ScatteredRay dielectric, fresnel;
	bool bDielectric = false, bFresnel = false;
	const Scalar ref = spf.GenerateScatteredRay(
		dielectric, fresnel, bDielectric, bFresnel, bFromInside,
		ri, Point2( Scalar( 1 ), Scalar( 0.5 ) ), noWarp, iorVal, nm, iorStack, true );

	DielectricLobeEntry<Scalar> list[6];
	unsigned int count = 0;

	if( bDielectric && ref < Scalar( 1 ) ) {
		const Scalar beer = bFromInside ? pow( tauVal, distance ) : Scalar( 1 );
		const Scalar k = beer * ( Scalar( 1 ) - ref );
		if( k > Scalar( 0 ) ) {
			DielectricLobeEntry<Scalar>& e = list[count++];
			e.lobe = eContinuationLobeTransmission;
			e.type = ScatteredRay::eRayRefraction;
			e.direction = Vector3Ops::Normalize( dielectric.ray.Dir() );
			e.kray = k;
			e.selectionWeight = k;
			e.etaScale = RadianceEtaScale( iorStack, dielectric.ior_stack );
			e.scat = scatVal;
			e.bHG = bHG;
			e.hasTransition = ( dielectric.ior_stack != 0 );
			if( dielectric.ior_stack ) {
				e.nextIORStack = std::make_shared<IORStack>( *dielectric.ior_stack );
			}
		}
	}
	if( bFresnel && ref > Scalar( 0 ) ) {
		DielectricLobeEntry<Scalar>& e = list[count++];
		e.lobe = eContinuationLobeGlossy;
		e.type = ScatteredRay::eRayReflection;
		e.direction = Vector3Ops::Normalize( fresnel.ray.Dir() );
		e.kray = ref;
		e.selectionWeight = ref;
		e.etaScale = Scalar( 1 );
		e.scat = noWarp;
		e.bHG = bHG;
		e.hasTransition = false;
	}

	if( count == 0 ) return CreateNullContinuationClosureNM();
	return new DielectricNMClosure( ri.ptIntersection, throughSurface, pathState, list, count );
}
