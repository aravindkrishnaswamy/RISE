//////////////////////////////////////////////////////////////////////
//
//  VCMIntegrator.cpp - Vertex Connection and Merging integrator.
//
//    Owns a BDPTIntegrator as its subpath generator and provides
//    post-pass conversion routines that derive the SmallVCM running
//    quantities (dVCM / dVC / dVM) from a BDPTVertex array produced
//    by BDPT's Generate{Light,Eye}Subpath.
//
//    Step 4 lands ConvertLightSubpath.  Later steps add
//    ConvertEyeSubpath and the full-strategy evaluators.
//
//  Author: Aravind Krishnaswamy
//  Date of Birth: April 14, 2026
//  Tabs: 4
//  Comments:
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include <cstring>
#include "../Utilities/IndependentSampler.h"
#include "VCMIntegrator.h"
#include "../Interfaces/IGeometry.h"		// CanBeAreaLight(): zero the s=0 competing light pdf for non-NEE-sampleable emitters
#include "BDPTIntegrator.h"
#include "../Interfaces/IScene.h"
#include "../Interfaces/IRayCaster.h"
#include "../Interfaces/IPixelFilter.h"
#include "../Interfaces/IMaterial.h"
#include "../Interfaces/IEmitter.h"
#include "../Interfaces/ILight.h"
#include "../Interfaces/IObject.h"
#include "../Interfaces/IObjectManager.h"
#include "../Geometry/SphereGeometry.h"
#include "../Geometry/BoxGeometry.h"
#include "../Lights/LightSampler.h"
#include "../Rendering/LuminaryManager.h"
#include "../Utilities/PathVertexEval.h"
#include "../Utilities/PathValueOps.h"
#include "../Utilities/Color/SpectralValueTraits.h"
#include "../Utilities/Color/RGBSpectra.h"		// Stage C slice 2: light-subpath throughput uplift
#include "../Utilities/Color/ColorUtils.h"
#include "../Utilities/BDPTUtilities.h"
#include "../Interfaces/ICamera.h"
#include "../Cameras/CameraUtilities.h"
#include "../Rendering/SplatFilm.h"
#include "../Rendering/RayCaster.h"
#include "../Utilities/GradedIndexMedium.h"


using namespace RISE;
using namespace RISE::Implementation;
using RISE::SpectralDispatch::PelTag;
using RISE::SpectralDispatch::NMTag;
using RISE::SpectralDispatch::SpectralValueTraits;

namespace {
    // DL-474: an upper Riemann sum for the decreasing positive-octant
    // sphere height. A fixed 16x16 grid uses 256 height evaluations.
    Scalar CornerStripUpper(Scalar a, Scalar b, Scalar cap=Scalar(1)) {
        constexpr unsigned cells=16;
        Scalar sum=0;
        for(unsigned i=0;i<cells;++i) for(unsigned j=0;j<cells;++j) {
            const Scalar x=a*Scalar(i)/cells, y=b*Scalar(j)/cells;
            const Scalar h=std::sqrt(std::max(Scalar(0),Scalar(1)-x*x-y*y));
            sum+=std::min(cap,h);
        }
        return sum*(a*b/Scalar(cells*cells));
    }
    Scalar BoxCornerFractionUpper(const Scalar* a,unsigned count) {
        Scalar fraction=count==2 ? Scalar(.25) : Scalar(.125);
        const Scalar slab=count==2 ? Scalar(3)/8 : Scalar(3)/16;
        for(unsigned i=0;i<count;++i) fraction+=slab*(a[i]-a[i]*a[i]*a[i]/3);
        const Scalar pair=count==2 ? Scalar(3)/(2*PI) : Scalar(3)/(4*PI);
        for(unsigned i=0;i<count;++i) for(unsigned j=i+1;j<count;++j)
            fraction+=pair*CornerStripUpper(a[i],a[j]);
        if(count==3) fraction+=Scalar(3)/(4*PI)*CornerStripUpper(a[0],a[1],a[2]);
        // Retained mass cannot exceed a full ball. Clamping the conservative
        // upper sum to this geometric bound preserves its upper-bound property.
        return std::min(Scalar(1),fraction);
    }
}

// Correct one certified object cut of the volume ball. Keeping its radius
// avoids the arbitrarily small kernels and unbounded boundary variance of a
// distance clamp. Own-box corners use a conservative retained-volume upper
// bound; multiple-object/unknown cuts keep the legacy kernel (DL-474 residual).
VCMNormalization VCMIntegrator::BoundaryVolumeNormalization(
    const VCMNormalization& norm, const BDPTVertex& vertex )
{
    if (vertex.type != BDPTVertex::MEDIUM || !norm.mVolumeObjects ||
        !(norm.mVolumeMergeRadius > 0)) return norm;
    struct Fraction final : IEnumCallback<IObject> {
        const BDPTVertex& v;
        const Scalar r;
        Scalar fraction = 1;
        unsigned cuts = 0;
        bool certified = true;
        bool ownSeen;
        Fraction(const BDPTVertex& vv, Scalar radius) : v(vv), r(radius), ownSeen(!vv.pMediumObject) {}
        bool operator()(const IObject& object) override {
            if (!object.IsWorldVisible()) return true;
            const bool own = &object == v.pMediumObject;
            if (own) ownSeen = true;
            const BoundingBox bounds = object.getBoundingBox();
            const Scalar dx=std::max(std::max(bounds.ll.x-v.position.x, v.position.x-bounds.ur.x), Scalar(0));
            const Scalar dy=std::max(std::max(bounds.ll.y-v.position.y, v.position.y-bounds.ur.y), Scalar(0));
            const Scalar dz=std::max(std::max(bounds.ll.z-v.position.z, v.position.z-bounds.ur.z), Scalar(0));
            const Scalar boxDistance=std::sqrt(dx*dx+dy*dy+dz*dz);
            if (!own && boxDistance >= r) return true;
            Scalar d=0;
            bool exact=false;
            const bool signedKnown=object.SignedDistanceLower(v.position,r,d,exact) && std::isfinite(d) && d!=0;
            if (own && (!signedKnown || !(d<0))) { certified=false; return true; }
            if (signedKnown && std::fabs(d) >= r) return true;
            // Zero carries no information (notably at CSG seams). A lower
            // bound can reject a cut, but only an exact primitive can price it.
            if (!signedKnown || !exact || (own && !(d<0))) { certified=false; return true; }
            const IGeometry* geometry=object.GetGeometry();
            if (!geometry) { certified=false; return true; }
            const Matrix4 world=object.GetFinalTransformMatrix();
            const Scalar scale=Vector3Ops::Magnitude(Vector3Ops::Transform(world,Vector3(1,0,0)));
            if (!(scale>0) || !std::isfinite(scale)) { certified=false; return true; }
            Scalar phi=1;
            if (typeid(*geometry)==typeid(BoxGeometry)) {
                const BoundingBox local=geometry->GenerateBoundingBox();
                const Point3 p=Point3Ops::Transform(object.GetFinalInverseTransformMatrix(),v.position);
                const Scalar distances[6]={(p.x-local.ll.x)*scale,(local.ur.x-p.x)*scale,
                    (p.y-local.ll.y)*scale,(local.ur.y-p.y)*scale,
                    (p.z-local.ll.z)*scale,(local.ur.z-p.z)*scale};
                unsigned faces=0, face=0;
                for(unsigned j=0;j<6;++j) if(std::fabs(distances[j])<r) { ++faces; face=j; }
                if(own && faces>=2 && faces<=3) {
                    Scalar clearances[3]; unsigned count=0;
                    for(unsigned axis=0;axis<3;++axis) {
                        const bool low=distances[2*axis]<r, high=distances[2*axis+1]<r;
                        if(low && high) { certified=false; return true; }
                        if(low || high) {
                            const Scalar clearance=distances[2*axis+(high?1:0)];
                            if(!(clearance>0)) { certified=false; return true; }
                            clearances[count++]=clearance/r;
                        }
                    }
                    if(count!=faces) { certified=false; return true; }
                    phi=BoxCornerFractionUpper(clearances,count);
                    if(!std::isfinite(phi) || !(phi>=Scalar(.125)) || !(phi<=Scalar(1))) { certified=false; return true; }
                    ++cuts; fraction=phi; return true;
                }
                if(faces!=1) { certified=false; return true; }
                for(unsigned j=0;j<6;++j) if(j!=face && !(distances[j]>=r)) { certified=false; return true; }
                // The current medium is inside its box. Another box must be
                // opaque or a different explicit medium; its excluded side is
                // inside, so the eye point must be outside it.
                if ((!own && (!(d>0) || (object.GetMaterial() && object.GetMaterial()->CouldLightPassThrough() && !object.GetInteriorMedium()))) ||
                    (own && !(distances[face]>0))) { certified=false; return true; }
                const Scalar a=std::fabs(distances[face])/r;
                phi=Scalar(.5)+Scalar(.75)*a-Scalar(.25)*a*a*a;
            } else if (typeid(*geometry)==typeid(SphereGeometry) && !own && d>0 &&
                (!object.GetMaterial() || !object.GetMaterial()->CouldLightPassThrough() || object.GetInteriorMedium())) {
                Point3 center;
                Scalar localRadius=0;
                geometry->GenerateBoundingSphere(center,localRadius);
                const Scalar R=localRadius*scale;
                if (!(R>0) || !std::isfinite(R)) { certified=false; return true; }
                Scalar excluded=0;
                if(r>=Scalar(2)*R+d) {
                    const Scalar a=R/r;
                    excluded=a*a*a;
                } else {
                    // Two spherical caps; factor the heights to avoid
                    // subtracting nearly equal squared radii at a large R/r.
                    const Scalar hR=(r-d)*(r+d)/(Scalar(2)*(R+d));
                    const Scalar hr=(r-d)*(Scalar(2)*R+d-r)/(Scalar(2)*(R+d));
                    const Scalar a=hr/r, b=hR/r;
                    excluded=Scalar(.75)*(a*a*(Scalar(1)-a/Scalar(3))+
                        b*b*(R/r-b/Scalar(3)));
                }
                // For an outside centre, a convex sphere excludes at most
                // half of the ball. This is a geometric bound, not an epsilon.
                if (!std::isfinite(excluded)) { certified=false; return true; }
                phi=Scalar(1)-std::max(Scalar(0),std::min(Scalar(.5),excluded));
            } else { certified=false; return true; }
            if (!(phi>=Scalar(.5)) || !(phi<=Scalar(1)) || !std::isfinite(phi)) { certified=false; return true; }
            ++cuts;
            fraction=phi;
            return true;
        }
    } f(vertex,norm.mVolumeMergeRadius);
    norm.mVolumeObjects->EnumerateObjects(f);
    if (!f.certified || !f.ownSeen || f.cuts!=1 || f.fraction==Scalar(1)) return norm;
    VCMNormalization local=norm;
    local.mVolumeNormalization /= f.fraction;
    local.mMisVolumeWeightFactor *= f.fraction;
    return local;
}

static inline Scalar AreaToSolidAngleFactor(
	const BDPTVertex& v,
	const Vector3& dirFromAdjacent
	);

//////////////////////////////////////////////////////////////////
// RGB → wavelength projection for a stored LIGHT-SUBPATH
// throughput (Stage C slice 2).
//
// The light pass runs on RGB and is NOT wavelength-matched to the
// eye pass: a light vertex is deposited once and then merged
// against eye vertices carrying arbitrary, per-sample wavelengths,
// so there is no single `nm` the store could have evaluated the
// subpath at.  Storing a `throughputNM` alongside the Pel one
// would therefore require running (or re-tracing) the light pass
// per hero wavelength -- a structural change to the two-pass VCM
// architecture, not a field addition.  Hence the projection here.
//
// It is an ILLUMINANT uplift, not a Rec.709 luma scalar.  The
// leading factor of a light-subpath throughput is the emitted Le,
// and since Stage C slice 2 every other source term in the engine
// (ILight::emittedRadianceNM, IEmitter::emittedRadianceNM,
// IPainter::GetRadianceNM, the radiance maps) emits the D65-shaped
// reference illuminant.  A luma scalar reused at every wavelength
// is FLAT, and a flat spectrum resolves to (1.205, 0.948, 0.909)
// on this film -- so the VM (merge) strategies would have landed
// on a different chroma than the VC (connect) strategies that share
// the same MIS partition, and a coloured light would merge grey.
//
// Exactness: the uplift round-trips to the stored RGB exactly for a
// grey/white light with no coloured bounce along the subpath.  With
// a coloured light, or after coloured reflectances multiply into
// the throughput, the product of reflectance spectra is
// approximated by the illuminant uplift of its RGB projection --
// the same chroma-preserving approximation FinalGatherShaderOp and
// the SSS ops make for a COMPUTED radiance.
//
// THE single place that builds the spectrum -- LightThroughputRadianceNM
// below just evaluates it.  `lv.throughput` is fixed once a LightVertex
// is deposited (ConvertLightSubpath) or rescaled (ClampOutlierThroughputs),
// so both call sites cache the returned RGBIlluminantSpectrum on the
// vertex (`LightVertex::throughputSpectrum`) instead of paying a fresh
// JH LUT lookup per merge CANDIDATE inside the per-eye-vertex candidate
// loop (EvaluateMerges).  sizeof(RGBIlluminantSpectrum) is 4 Scalars (a
// 3-coefficient RGBSigmoidPolynomial + a scale) -- 32 bytes/vertex on a
// build with Scalar==double, i.e. the same order as the existing
// RISEPel throughput field it sits beside.
RGBIlluminantSpectrum VCMIntegrator::LightThroughputSpectrum( const RISEPel& p )
{
	RISEPel c = p;
	// FromRGB takes the max channel as its scale, so a single
	// negative component flips the scale and corrupts every
	// wavelength (FinalGatherShaderOp guards the same boundary).
	ColorMath::EnsurePositve( c );
	return RGBIlluminantSpectrum::FromRGB( c );
}

Scalar VCMIntegrator::LightThroughputRadianceNM( const RISEPel& p, const Scalar nm )
{
	return LightThroughputSpectrum( p ).Eval( nm );
}


namespace
{
	// Local copy of BDPT's internal ray epsilon so VCM doesn't
	// touch BDPTIntegrator's private constants.
	static const Scalar VCM_RAY_EPSILON = 1e-6;

	// Local helper: unoccluded segment test.  Mirrors
	// BDPTIntegrator::IsVisible so VCM doesn't touch BDPT.
	inline bool VCMIsVisible( const IRayCaster& caster, const Point3& p1, const Point3& p2, ISampler& sampler, MediumBoundaryHits* boundaries )
	{
		Vector3 d = Vector3Ops::mkVector3( p2, p1 );
		const Scalar dist = Vector3Ops::Magnitude( d );
		if( dist <= 0 || (!boundaries && dist < VCM_RAY_EPSILON) ) {
			return true;
		}
		d = d * ( Scalar( 1 ) / dist );
		Ray shadowRay( p1, d );
		// The original ray covers both endpoint tails for medium records.
		return !caster.CastShadowRaySampled( shadowRay, dist - VCM_RAY_EPSILON, sampler, boundaries, dist, VCM_RAY_EPSILON );
	}

	//////////////////////////////////////////////////////////////////
	// DL-317: the BSSRDF / random-walk jump is a BARRIER in VCM's MIS.
	//
	// A subsurface event relocates the path from the hit where it went
	// in (`x_o`, which the generator marks delta) to a sampled ENTRY
	// vertex `x_i` (`isBSSRDFEntry`).  That relocation is not an edge:
	// nothing can connect x_o to x_i, and the reverse density of the
	// jump (sampling x_o from x_i) is never evaluated -- for a random
	// walk it has no closed form at all.  So the strategies that can
	// produce a path through the jump are exactly the ones that split
	// it on the FAR side of the subpath that SAMPLED the jump:
	//
	//   eye-sampled jump (eye subpath ... x_o, x_i, w1 ...):
	//     at x_i: NEE, a connection to a light vertex, and a merge with
	//       a photon ARRIVING at x_i -- every entry is connectible since
	//       DL-375 (a random-walk entry prices Sw with the exact
	//       dielectric transmission, RandomWalkEntryBSDF; before it a
	//       random-walk entry admitted none of these);
	//     at w1 and beyond: every ordinary strategy.
	//     NOT: anything that makes the light cover x_i and x_o (connect
	//       x_o--x_i, merge at x_o through the jump, or deeper).
	//   light-sampled jump: the same coverage problem mirrored, and no
	//     reverse jump density with which to MIS it against the eye-
	//     sampled one.  Both families estimate the SAME integral, so
	//     keeping both with each partition-of-unity closed over itself
	//     counts the path twice.  The partition is therefore by PATH:
	//     a path belongs to the EYE-sampled family whenever that family
	//     has at least one strategy for it, and to the LIGHT-sampled
	//     family only when it has none -- e.g. a point light reaching
	//     the jump only through a delta interface (index-matched glass
	//     around it), which no NEE / connection / merge at the entry can
	//     cross and BSDF sampling onward can never hit.  (Before DL-375
	//     a point light feeding a random-walk entry directly was such a
	//     class too; a connectible random-walk entry covers it.)  Whether it has
	//     one depends on the light-side segment between the jump and
	//     the light (or the previous kept jump) -- which strategies the
	//     eye family has there, BDPTUtilities::LightSegmentEyeWitness --
	//     and (DL-380) on whether the eye walk's depth caps let it
	//     generate the covering subpath, which depends on the eye part
	//     of the path too: BDPTUtilities::LightJumpPartition, per
	//     strategy.
	//
	// The running quantities follow directly.  At x_i, (dVCM, dVC, dVM)
	// = 0: every term they carry reserves mass for a strategy in which
	// the light covers x_i AND what lies behind it, i.e. one that splits
	// across the jump.  (The pre-DL-317 dVCM = 1/pdfSurface reserved the
	// connection x_o--x_i.)  The onward update from x_i is the ordinary
	// non-specular one applied to that zero state -- dVCM' = 1/p_w (NEE
	// and connections at x_i), dVC' = (cos/p_w) * eta_VM and dVM' =
	// cos/p_w (the merge at x_i) -- WHEN x_i is connectible (every entry
	// since DL-375); a non-connectible entry would support none of those,
	// so all three would stay 0.  (Pre-DL-317 it took the non-specular
	// update regardless, reserving a phantom NEE at the then
	// non-connectible random-walk entry: DL-126's pattern.)
	//////////////////////////////////////////////////////////////////

	/// Running quantities AT a BSSRDF / random-walk entry vertex: nothing
	/// on the far side of the jump is a strategy, so nothing is reserved.
	inline VCMMisQuantities BSSRDFEntryVertexState()
	{
		return VCMMisQuantities();
	}

	/// Running quantities for the vertex AFTER a BSSRDF / random-walk
	/// entry `verts[i]` (whose own state is BSSRDFEntryVertexState()).
	inline VCMMisQuantities ApplyBSSRDFEntryOnwardUpdate(
		const std::vector<BDPTVertex>& verts,
		const std::size_t i,
		const VCMNormalization& norm
		)
	{
		const VCMMisQuantities zero = BSSRDFEntryVertexState();
		if( i + 1 >= verts.size() ) {
			return zero;
		}

		const BDPTVertex& v = verts[i];
		// A non-connectible entry: no NEE, connection or merge can use
		// it, so the vertex after it reserves nothing.  (Random-walk
		// entries were the case until DL-375 made them connectible.)
		if( !v.isConnectible ) {
			return zero;
		}

		const BDPTVertex& next = verts[i + 1];
		if( next.pdfFwd <= 0 ) {
			return zero;
		}

		const Vector3 nextStep = Vector3Ops::mkVector3( next.position, v.position );
		const Scalar nextDistSq = Vector3Ops::SquaredModulus( nextStep );
		if( nextDistSq <= 0 ) {
			return zero;
		}
		const Scalar nextDist = std::sqrt( nextDistSq );
		const Vector3 wo = nextStep * ( Scalar( 1 ) / nextDist );
		const Scalar nextFactor = AreaToSolidAngleFactor( next, -wo );
		if( nextFactor <= 0 ) {
			return zero;
		}

		// The recurrence tracks geometric area densities. The BSDF PDF
		// already contains its shading-frame sampling distribution.
		const Scalar cosThetaOut = AreaToSolidAngleFactor( v, wo );
		const Scalar bsdfDirPdfW = next.pdfFwd * (next.pEnvLight ? Scalar(1) : nextDistSq) / nextFactor;
		return ApplyBsdfSamplingUpdate(
			zero, cosThetaOut, bsdfDirPdfW, Scalar( 0 ), false, norm );
	}

	/// DL-317: merging is a live strategy (mirrors EvaluateMerges' gate).
	inline bool MergingActive( const VCMNormalization& norm )
	{
		return norm.mEnableVM && norm.mMergeRadiusSq > 0 && norm.mVmNormalization > 0;
	}

	//////////////////////////////////////////////////////////////////
	// DL-469: volume merging.
	//
	// VCM used to merge on SURFACES only, while its MIS recurrence
	// (ApplyBsdfSamplingUpdate at a medium vertex, and the endpoint
	// weights of NEE / splat / connections) counted a merge at every
	// MEDIUM vertex too, with the surface factor.  Two defects followed:
	//   - that phantom strategy took MIS mass from the strategies that
	//     do run (multiple scattering in fog read ~5 % low whenever a
	//     mergeable surface turned surface merging on), and
	//   - a path whose only connectible vertex is a medium scatter
	//     sandwiched between delta surfaces -- L  S...S  M  S...S  E with
	//     a delta-position light, e.g. fog behind an index-matched glass
	//     wall lit by a point light and seen through it -- had NO
	//     strategy at all (fog box: VCM 0.80 of PT, the deficit equal to
	//     PT's single-scatter share; BDPT loses it too).
	// Both close by making the counted strategy real: a merge at medium
	// vertices (eye vertex M_e, stored light vertex M_l, |M_l - M_e| < r_v,
	// uniform 3-D ball kernel), whose MIS factor eta_v = N 4/3 pi r_v^3
	// enters the recurrence in place of the surface factor at medium
	// vertices (VertexMergeFactorVC / VM).  Its weight is SmallVCM's merge
	// weight with eta_v: dVM == dVC / eta_s, so
	//     wLight = ( dVCM_l + dVC_l * p_eye(M -> l) ) / eta_v
	//     wCamera = ( dVCM_e + dVC_e * p_l(M -> e) ) / eta_v
	// For the sandwiched class every other strategy is absent, the
	// running quantities are 0 behind the delta surfaces, and the weight
	// is 1.
	//
	// Both stored throughputs carry the scattering coefficient at their
	// own vertex (BDPTIntegrator's ComputeMediumScatterWeight), and the
	// path has it once, so the estimate divides it out at the eye vertex:
	//     T_e * p(wi, wo) / sigma_s(M_e) * T_l / eta_v  * w
	// Memory: medium light vertices are stored with probability q
	// (VolumeStoreAccepted; the rasterizer picks q per render from a
	// stored-vertex budget) and carry T_l / q, so the merge stays
	// unbiased and its sampling density is q times the unthinned one:
	// the MIS factor is q eta_v (mMisVolumeWeightFactor) everywhere it
	// appears -- the recurrence, every endpoint weight and the merge
	// weight above (read "/ eta_v" in the weights as "/ (q eta_v)").
	// A merge only pairs vertices of the same medium object.
	// The radius is sized by the rasterizer (VCMRasterizerBase,
	// "volume-merge radius") and shrinks per pass.
	//////////////////////////////////////////////////////////////////

	/// DL-469: the medium-vertex thinning draw, Bernoulli(q).  A hash of
	/// the vertex position, its index i along the light subpath and the
	/// pass seed: the
	/// position is itself a continuous random variable of the light
	/// walk, so the hashed uniform is independent of the integrand.
	inline bool VolumeStoreAccepted( const Point3& p, const unsigned int index, const VCMNormalization& norm )
	{
		const Scalar q = norm.mVolumeStoreProbability;
		if( !( q < 1 ) ) {
			return true;
		}
		uint64_t h = 0x9E3779B97F4A7C15ull ^ ( static_cast<uint64_t>( norm.mVolumeThinSeed ) << 32 ) ^ index;
		const double c[3] = { p.x, p.y, p.z };
		for( int k = 0; k < 3; k++ ) {
			uint64_t bits = 0;
			std::memcpy( &bits, &c[k], sizeof( bits ) );
			h ^= bits + 0x9E3779B97F4A7C15ull + ( h << 6 ) + ( h >> 2 );
			// splitmix64 finalizer
			h ^= h >> 30; h *= 0xBF58476D1CE4E5B9ull;
			h ^= h >> 27; h *= 0x94D049BB133111EBull;
			h ^= h >> 31;
		}
		const Scalar u = static_cast<Scalar>( h >> 11 ) * ( Scalar( 1 ) / Scalar( 9007199254740992.0 ) );
		return u < q;
	}

	/// 1 / sigma_s at a medium vertex (per channel; 0 where sigma_s is 0,
	/// where both stored throughputs are 0 too).
	template<class Tag>
	inline typename SpectralValueTraits<Tag>::value_type
	InverseScatteringAt( const BDPTVertex& v, const Tag& tag );

	template<>
	inline RISEPel InverseScatteringAt<PelTag>( const BDPTVertex& v, const PelTag& )
	{
		RISEPel inv( 0, 0, 0 );
		if( v.pMediumVol ) {
			const MediumCoefficients c = v.pMediumVol->GetCoefficients( v.position );
			for( int k = 0; k < 3; k++ ) {
				inv[k] = c.sigma_s[k] > 0 ? Scalar( 1 ) / c.sigma_s[k] : Scalar( 0 );
			}
		}
		return inv;
	}

	template<>
	inline Scalar InverseScatteringAt<NMTag>( const BDPTVertex& v, const NMTag& tag )
	{
		if( !v.pMediumVol ) {
			return 0;
		}
		const MediumCoefficientsNM c = v.pMediumVol->GetCoefficientsNM( v.position, tag.nm );
		return c.sigma_s > 0 ? Scalar( 1 ) / c.sigma_s : Scalar( 0 );
	}

	/// DL-317 / DL-380: whether the LIGHT family keeps a strategy whose
	/// light part ends at lightVerts[k] -- i.e. whether the EYE family has
	/// no strategy for that path within the eye walk's depth caps
	/// (`BDPTUtilities::LightJumpPartition`, shared with BDPT/MLT).
	/// `eyeSurface` is the eye part's own eye-walk surface count.
	inline BDPTUtilities::EyeWalkCaps VCMEyeWalkCaps( const BDPTIntegrator& bdpt )
	{
		return BDPTUtilities::MakeEyeWalkCaps(
			bdpt.GetMaxEyeDepth(), bdpt.GetStabilityConfig().maxVolumeBounce );
	}

	//////////////////////////////////////////////////////////////////
	// DL-467: the depth-cap window on the recurrence MIS.
	//
	// VCM's weight for a strategy is 1 / (1 + wLight + wCamera), and the
	// running quantities make wLight a sum over the strategies that hand
	// the light subpath's trailing vertices to the EYE (wCamera the
	// mirror: eye vertices handed to the LIGHT), each term paired with
	// the merge at the deepest vertex handed over.  Grouped by LEVEL m =
	// how many vertices change hands, the terms of level m in wLight at
	// light vertex y_k are the connection whose eye part covers
	// y_k..y_{k-m+1} and the merge at y_{k-m+1}; both need the EYE walk
	// to generate those vertices on top of its own, so both exist iff
	// that walk stays within max_eye_depth / its iteration budget (the
	// LIGHT walk only gets shorter).  Mirrored for wCamera.  Before
	// DL-467 every level was reserved whatever the caps -- a strategy
	// that cannot be generated kept density in the denominator and the
	// strategies that do exist lost it (closed Lambertian box at
	// max_eye_depth 1 / max_light_depth 1: VCM 0.0643 against BDPT's
	// cap-invariant 0.0839; BDPT was fixed the same way in DL-351).
	//
	// The walk counts are DL-380's (BDPTUtilities::CountsAsSurfaceHit:
	// a light root joining the EYE part is the eye's hit on the emitter,
	// or its escape for an environment root; the light walk never counts
	// its root).  The counts grow with m, so the existing levels are a
	// prefix 1..m*; levels past m* are removed by replaying the stamped
	// affine (dVC, dVM) steps (VCMMisQuantities::xf / xg*) from the
	// record j = e - m* + 1 with its dVC and dVM zeroed -- dVCM_j is the
	// level-m* connection, dVC_j / dVM_j hold every deeper level.  When
	// no level is cut the record is returned untouched, so a render
	// whose caps never bind is bit-identical.  A subsurface ENTRY ends
	// the scan: the recurrence already zeroes everything at and past it
	// (DL-317), so no cut is needed there.
	//////////////////////////////////////////////////////////////////

	/// Both walks' caps.
	struct VCMDepthCaps
	{
		BDPTUtilities::EyeWalkCaps eye;
		long long lightSurface;		///< max_light_depth
		long long lightIterations;	///< WalkIterationBudget( max_light_depth, max_volume_bounce )
	};

	inline VCMDepthCaps MakeVCMDepthCaps( const BDPTIntegrator& bdpt )
	{
		VCMDepthCaps c;
		c.eye = BDPTUtilities::MakeEyeWalkCaps(
			bdpt.GetMaxEyeDepth(), bdpt.GetStabilityConfig().maxVolumeBounce );
		c.lightSurface = static_cast<long long>( bdpt.GetMaxLightDepth() );
		c.lightIterations = static_cast<long long>( BDPTUtilities::WalkIterationBudget(
			bdpt.GetMaxLightDepth(), bdpt.GetStabilityConfig().maxVolumeBounce ) );
		return c;
	}

	//////////////////////////////////////////////////////////////////
	// DL-471: the per-type bounce caps, applied per PATH at every strategy
	// (BDPTUtilities::JoinedTypeCapStatus / MergeTypeCapStatus; see the
	// contract there).  A counted connection endpoint whose material
	// has more than one possible lobe type, one of them capped
	// (IMaterial::ConnectionScatterTypes), is priced -- since DL-481 -- by
	// the sum over its ALLOWED lobe labels when the material splits its
	// value by label (JoinedTypeCapPlan / MergeTypeCapPlan +
	// AllowedTypeProduct at the splat, connection and surface-merge sites
	// below; the recurrence's densities are the aggregate ones and stay
	// untouched).  Only a material with NO split cannot price the path.
	// BDPT's MISWeight drops exactly
	// those strategies; VCM's recurrence weights are running sums that
	// cannot drop one strategy (DL-502), so a path that HAS such a vertex
	// at a counted position (BDPTUtilities::AnyNeedsTypeSplit -- a
	// property of the path, so every strategy agrees) is estimated by the
	// s = 0 (emitter hit) and s = 1 (NEE) strategies alone, weighted
	// against each other only: every other strategy skips it, S0 keeps
	// only the NEE term of wCamera, NEE drops wCamera.  Neither strategy
	// ever has a counted endpoint, so the weights still partition the
	// strategies that remain -- but a path S0 / NEE cannot reach (a
	// point-light caustic onto such a receiver) is LOST under a cap that
	// can bind (DL-502).  Inert unless some cap can bind
	// (BDPTUtilities::MakeBounceTypeCaps).
	//////////////////////////////////////////////////////////////////
	inline BDPTUtilities::BounceTypeCaps VCMBounceTypeCaps( const BDPTIntegrator& bdpt )
	{
		const StabilityConfig& c = bdpt.GetStabilityConfig();
		return BDPTUtilities::MakeBounceTypeCaps(
			c.maxDiffuseBounce, c.maxGlossyBounce, c.maxTransmissionBounce, c.maxTranslucentBounce,
			bdpt.GetMaxEyeDepth(), bdpt.GetMaxLightDepth() );
	}

	/// A walk's counts toward its caps.
	struct VCMWalkCount
	{
		long long surface;
		long long volume;
		bool escape;
		VCMWalkCount() : surface( 0 ), volume( 0 ), escape( false ) {}
	};

	/// out[j] = the eye walk's counts for eyeVerts[1..j], for every j.
	inline void EyePrefixCounts( const std::vector<BDPTVertex>& eyeVerts, std::vector<VCMWalkCount>& out )
	{
		out.assign( eyeVerts.size(), VCMWalkCount() );
		for( std::size_t q = 1; q < eyeVerts.size(); q++ ) {
			out[q] = out[q - 1];
			if( BDPTUtilities::CountsAsSurfaceHit( eyeVerts[q] ) ) out[q].surface++;
			else if( eyeVerts[q].type == BDPTVertex::MEDIUM ) out[q].volume++;
			else if( eyeVerts[q].type == BDPTVertex::LIGHT ) out[q].escape = true;
		}
	}

	/// The light walk's counts for lightVerts[1..k] (the root never counts).
	inline VCMWalkCount LightPrefixCount( const std::vector<BDPTVertex>& lightVerts, const std::size_t k )
	{
		VCMWalkCount c;
		for( std::size_t q = 1; q <= k && q < lightVerts.size(); q++ ) {
			if( BDPTUtilities::CountsAsSurfaceHit( lightVerts[q] ) ) c.surface++;
			else if( lightVerts[q].type == BDPTVertex::MEDIUM ) c.volume++;
		}
		return c;
	}

	/// What the eye walk would count for lightVerts[0..k] (DL-380: an
	/// environment root is an escape, any other root a surface hit), less
	/// lightVerts[k] when `firstFree`.  Feeds LightSideWindow's fast exit.
	inline VCMWalkCount LightHandedCount(
		const std::vector<BDPTVertex>& lightVerts,
		const VCMWalkCount& lightPrefix,	///< LightPrefixCount( lightVerts, k )
		const std::size_t k,
		const bool firstFree
		)
	{
		VCMWalkCount c = lightPrefix;
		const BDPTVertex& root = lightVerts[0];
		if( root.type == BDPTVertex::LIGHT && root.pEnvLight ) c.escape = true;
		else c.surface++;
		if( firstFree && k > 0 ) {
			if( BDPTUtilities::CountsAsSurfaceHit( lightVerts[k] ) ) c.surface--;
			else if( lightVerts[k].type == BDPTVertex::MEDIUM ) c.volume--;
		}
		return c;
	}

	/// The light walk would count eyeVerts[1..e] (eyePrefix[e]) less
	/// eyeVerts[e] when `firstFree` -- the other side's fast-exit input.
	inline VCMWalkCount EyeHandedCount(
		const std::vector<VCMWalkCount>& eyePrefix,
		const std::size_t e,
		const bool firstFree
		)
	{
		return firstFree ? eyePrefix[e - 1] : eyePrefix[e];
	}

	inline bool LightWalkCanGenerate( const VCMWalkCount& c, const VCMDepthCaps& caps )
	{
		return c.surface <= caps.lightSurface && c.surface + c.volume <= caps.lightIterations;
	}

	/// The record at `e` with every level past `kept` removed (kept >= 1).
	inline VCMMisQuantities ReplayWindow(
		const std::vector<VCMMisQuantities>& mis,
		const std::size_t e,
		const std::size_t kept
		)
	{
		const std::size_t j = e + 1 - kept;
		VCMMisQuantities s = mis[j];
		s.dVC = 0;
		s.dVM = 0;
		for( std::size_t i = j + 1; i <= e; i++ ) {
			s.dVC = mis[i].xf * s.dVC + mis[i].xgVC;
			s.dVM = mis[i].xf * s.dVM + mis[i].xgVM;
		}
		s.dVCM = mis[e].dVCM;
		return s;
	}

	/// Result of a window query: `none` means not even level 1 exists
	/// (the caller's whole w term is 0); otherwise `mis` is the record to
	/// use in place of the stored one.
	struct VCMWindowed
	{
		bool none;
		VCMMisQuantities mis;
	};

	/// wLight's window at light record `k`: levels hand lightVerts[k],
	/// [k-1], ..., [0] to an eye walk that already has `eyeBase`.
	/// `firstFree`: level 1's vertex is already in eyeBase (a merge AT
	/// lightVerts[k]).
	inline VCMWindowed LightSideWindow(
		const std::vector<BDPTVertex>& lightVerts,
		const std::vector<VCMMisQuantities>& lightMis,
		const std::size_t k,
		VCMWalkCount eyeBase,
		const bool firstFree,
		const VCMDepthCaps& caps,
		const VCMWalkCount& handed
		)
	{
		VCMWindowed r;
		r.none = false;
		r.mis = lightMis[k];
		// Fast exit: handing over EVERY vertex the levels can reach
		// (`handed`: the eye-walk counts of lightVerts[0..k], root included,
		// less lightVerts[k] when firstFree) stays within the eye walk's
		// caps, so no level is cut.
		if( BDPTUtilities::EyeWalkCanGenerate( eyeBase.surface + handed.surface,
				eyeBase.volume + handed.volume, eyeBase.escape || handed.escape, caps.eye ) ) {
			return r;
		}
		for( std::size_t m = 1; m <= k + 1; m++ ) {
			const std::size_t idx = k + 1 - m;
			const BDPTVertex& v = lightVerts[idx];
			if( v.isBSSRDFEntry ) {
				return r;
			}
			if( !( m == 1 && firstFree ) ) {
				if( idx == 0 ) {
					if( v.type == BDPTVertex::LIGHT && v.pEnvLight ) eyeBase.escape = true;
					else eyeBase.surface++;
				} else if( BDPTUtilities::CountsAsSurfaceHit( v ) ) {
					eyeBase.surface++;
				} else if( v.type == BDPTVertex::MEDIUM ) {
					eyeBase.volume++;
				}
			}
			if( !BDPTUtilities::EyeWalkCanGenerate( eyeBase.surface, eyeBase.volume, eyeBase.escape, caps.eye ) ) {
				if( m == 1 ) {
					r.none = true;
				} else {
					r.mis = ReplayWindow( lightMis, k, m - 1 );
				}
				return r;
			}
		}
		return r;
	}

	/// wCamera's window at eye record `e`: levels hand eyeVerts[e], [e-1],
	/// ..., [1] to a light walk that already has `lightBase`.
	/// `firstFree`: level 1's vertex is already in lightBase (a merge at
	/// eyeVerts[e]) or is the light root (an emitter hit, s == 0).
	inline VCMWindowed EyeSideWindow(
		const std::vector<BDPTVertex>& eyeVerts,
		const std::vector<VCMMisQuantities>& eyeMis,
		const std::size_t e,
		VCMWalkCount lightBase,
		const bool firstFree,
		const VCMDepthCaps& caps,
		const VCMWalkCount& handed
		)
	{
		VCMWindowed r;
		r.none = false;
		r.mis = eyeMis[e];
		// Fast exit: handing over EVERY vertex the levels can reach
		// (`handed`: the light-walk counts of eyeVerts[1..e], less
		// eyeVerts[e] when firstFree) stays within the light walk's caps.
		{
			VCMWalkCount all = lightBase;
			all.surface += handed.surface;
			all.volume += handed.volume;
			if( LightWalkCanGenerate( all, caps ) ) {
				return r;
			}
		}
		for( std::size_t m = 1; m <= e; m++ ) {
			const std::size_t idx = e + 1 - m;
			const BDPTVertex& v = eyeVerts[idx];
			if( v.isBSSRDFEntry ) {
				return r;
			}
			if( !( m == 1 && firstFree ) ) {
				if( BDPTUtilities::CountsAsSurfaceHit( v ) ) {
					lightBase.surface++;
				} else if( v.type == BDPTVertex::MEDIUM ) {
					lightBase.volume++;
				}
			}
			if( !LightWalkCanGenerate( lightBase, caps ) ) {
				if( m == 1 ) {
					r.none = true;
				} else {
					r.mis = ReplayWindow( eyeMis, e, m - 1 );
				}
				return r;
			}
		}
		return r;
	}

	/// DL-470: wLight's window for a merge AT the stored light vertex
	/// `lv` (level 1 is free: the merging eye walk already holds the
	/// merge point), read from the store's step pool -- LightSideWindow
	/// with firstFree, without the subpath array.  `eyeBase` is the
	/// merging eye prefix's count (merge vertex included).  Returns the
	/// (dVC, dVM) to use in place of lv.mis's; dVCM (level 1) is never
	/// cut.  No cut -> lv.mis's values verbatim.
	inline void MergeLightSideWindow(
		const LightVertex& lv,
		const VCMStep* steps,		///< LightVertexStore::StepsOf( lv )
		VCMWalkCount eyeBase,
		const VCMDepthCaps& caps,
		Scalar& dVC,
		Scalar& dVM
		)
	{
		dVC = lv.mis.dVC;
		dVM = lv.mis.dVM;
		if( !steps ) {
			return;
		}
		const std::size_t k = lv.pathLength;
		// Fast exit: the levels hand at most the k vertices y_0..y_{k-1},
		// each adding at most one to the eye walk's surface count and one
		// to its iteration count (the merging prefix has not escaped).
		if( BDPTUtilities::EyeWalkCanGenerate( eyeBase.surface + static_cast<long long>( k ),
				eyeBase.volume, false, caps.eye ) ) {
			return;
		}
		for( std::size_t m = 2; m <= k + 1; m++ ) {
			const unsigned char kind = steps[k + 1 - m].kind;
			if( kind & kVCMStepEntry ) {
				return;
			}
			if( kind & kVCMStepSurface ) eyeBase.surface++;
			else if( kind & kVCMStepMedium ) eyeBase.volume++;
			else if( kind & kVCMStepEscape ) eyeBase.escape = true;
			if( !BDPTUtilities::EyeWalkCanGenerate( eyeBase.surface, eyeBase.volume, eyeBase.escape, caps.eye ) ) {
				ReplayStepWindow( steps, k, m - 1, dVC, dVM );
				return;
			}
		}
	}

	/// DL-317: running quantities for the vertex AFTER a KEPT light-side
	/// entry `verts[i]` (whose own state is zero).  Only the connection
	/// with the light ending AT the entry exists (a connectible diffusion
	/// entry); a merge there does not -- entry vertices are never stored
	/// for merging -- so dVC and dVM stay 0.
	inline VCMMisQuantities ApplyLightEntryOnwardUpdate(
		const std::vector<BDPTVertex>& verts,
		const std::size_t i,
		const VCMNormalization& norm
		)
	{
		VCMMisQuantities r = ApplyBSSRDFEntryOnwardUpdate( verts, i, norm );
		r.dVC = 0;
		r.dVM = 0;
		return r;
	}

	//////////////////////////////////////////////////////////////////
	// Tag-dispatched helpers used by the templated VCM evaluators.
	// Each pair forwards to the existing Pel or NM implementation
	// based on the compile-time tag, producing zero-overhead dispatch
	// that lets the 5 evaluator methods share a single template body.
	//////////////////////////////////////////////////////////////////

	/// BDPTVertex throughput field picker.  Pel reads v.throughput,
	/// NM reads v.throughputNM.  Both fields coexist on every vertex.
	template<class Tag>
	inline typename SpectralValueTraits<Tag>::value_type
	VertexThroughput( const BDPTVertex& v, const Tag& tag );

	template<>
	inline RISEPel VertexThroughput<PelTag>( const BDPTVertex& v, const PelTag& )
	{
		return v.throughput;
	}

	template<>
	inline Scalar VertexThroughput<NMTag>( const BDPTVertex& v, const NMTag& )
	{
		return v.throughputNM;
	}

	/// IEmitter::emittedRadiance dispatcher.  IEmitter provides both
	/// Pel and NM virtuals, so the dispatch is direct.
	template<class Tag>
	inline typename SpectralValueTraits<Tag>::value_type
	EvalEmitterRadiance(
		const IEmitter& emitter,
		const RayIntersectionGeometric& ri,
		const Vector3& outDir,
		const Vector3& normal,
		const Tag& tag );

	template<>
	inline RISEPel EvalEmitterRadiance<PelTag>(
		const IEmitter& emitter,
		const RayIntersectionGeometric& ri,
		const Vector3& outDir,
		const Vector3& normal,
		const PelTag& )
	{
		return emitter.emittedRadiance( ri, outDir, normal );
	}

	template<>
	inline Scalar EvalEmitterRadiance<NMTag>(
		const IEmitter& emitter,
		const RayIntersectionGeometric& ri,
		const Vector3& outDir,
		const Vector3& normal,
		const NMTag& tag )
	{
		return emitter.emittedRadianceNM( ri, outDir, normal, tag.nm );
	}

	/// ILight::emittedRadiance dispatcher.  Pel takes the RGB virtual;
	/// NM takes `ILight::emittedRadianceNM`, which evaluates the light's
	/// own illuminant spectrum at the wavelength (Stage C slice 2).  It
	/// used to apply a Rec.709 luma scalar reused at every wavelength,
	/// which rendered coloured point / spot / directional lights
	/// spectrally grey.
	template<class Tag>
	inline typename SpectralValueTraits<Tag>::value_type
	EvalLightRadiance( const ILight& light, const Vector3& dir, const Tag& tag );

	template<>
	inline RISEPel EvalLightRadiance<PelTag>(
		const ILight& light, const Vector3& dir, const PelTag& )
	{
		return light.emittedRadiance( dir );
	}

	template<>
	inline Scalar EvalLightRadiance<NMTag>(
		const ILight& light, const Vector3& dir, const NMTag& tag )
	{
		return light.emittedRadianceNM( dir, tag.nm );
	}

	/// IRadianceMap::GetRadiance dispatcher (env-IBL).  Used when a
	/// light vertex carries `pEnvLight != NULL` (sampled via
	/// LightSampler::SampleEnvLightEmission).  Pel route is direct;
	/// NM route uses the wavelength-aware GetRadianceNM virtual.
	template<class Tag>
	inline typename SpectralValueTraits<Tag>::value_type
	EvalEnvRadiance(
		const IRadianceMap& env, const Ray& probe,
		const RasterizerState& rast, const Tag& tag );

	template<>
	inline RISEPel EvalEnvRadiance<PelTag>(
		const IRadianceMap& env, const Ray& probe,
		const RasterizerState& rast, const PelTag& )
	{
		return env.GetRadiance( probe, rast );
	}

	template<>
	inline Scalar EvalEnvRadiance<NMTag>(
		const IRadianceMap& env, const Ray& probe,
		const RasterizerState& rast, const NMTag& tag )
	{
		return env.GetRadianceNM( probe, rast, tag.nm );
	}

	/// Signed magnitude summary used by the "skip if contribution is
	/// non-positive" gates inside the templated evaluator bodies.
	/// Matches the pre-refactor gate semantics exactly:
	///   Pel: `ColorMath::MaxValue(v) <= 0` skips when the largest
	///        channel is <= 0 (RGB is treated as a signed triple).
	///   NM:  `v <= 0` skips negative or zero scalar contributions.
	///
	/// DO NOT change the NM specialization to fabs — negative
	/// spectral values are meaningful as "drop this sample" signals
	/// (a bug elsewhere would otherwise accumulate into the film);
	/// the pre-refactor code relied on the signed comparison as an
	/// implicit assertion.
	///
	/// For absolute-magnitude needs (Russian roulette, clamping) use
	/// a different helper — the two concerns must stay separate.
	inline Scalar PositiveMagnitude( const RISEPel& v ) { return ColorMath::MaxValue( v ); }
	inline Scalar PositiveMagnitude( const Scalar  v ) { return v; }

	/// LightVertex throughput field picker.  The LightVertexStore holds
	/// Pel throughputs only -- the light pass is not wavelength-matched
	/// to the eye pass, so there is no single `nm` it could have been
	/// traced at.  The NM merge path projects with
	/// `VCMIntegrator::LightThroughputRadianceNM` (illuminant uplift); see its
	/// comment block for why that is the right projection and where it
	/// is exact.
	template<class Tag>
	inline typename SpectralValueTraits<Tag>::value_type
	LightVertexThroughput( const LightVertex& lv, const Tag& tag );

	template<>
	inline RISEPel LightVertexThroughput<PelTag>( const LightVertex& lv, const PelTag& )
	{
		return lv.throughput;
	}

	template<>
	inline Scalar LightVertexThroughput<NMTag>( const LightVertex& lv, const NMTag& tag )
	{
		// Perf: lv.throughputSpectrum is built ONCE at deposit /
		// rescale time (VCMIntegrator::LightThroughputSpectrum); this
		// used to call LightThroughputRadianceNM (a fresh JH LUT
		// lookup) once per merge CANDIDATE inside EvaluateMerges'
		// candidate loop.  Bit-identical result, just cached.
		return lv.throughputSpectrum.Eval( tag.nm );
	}

	/// Convert a contribution to an RGB splat value for writing to
	/// SplatFilm.  Pel passes through; NM applies the CIE XYZ
	/// wavelength → tri-stimulus conversion.  Returns (valid, RISEPel).
	/// When conversion fails (e.g. NM is out of the visible range),
	/// returns (false, zero).
	template<class Tag>
	inline std::pair<bool, RISEPel> ToSplatRGB(
		const typename SpectralValueTraits<Tag>::value_type& v, const Tag& tag );

	template<>
	inline std::pair<bool, RISEPel> ToSplatRGB<PelTag>(
		const RISEPel& v, const PelTag& )
	{
		return std::make_pair( true, v );
	}

	template<>
	inline std::pair<bool, RISEPel> ToSplatRGB<NMTag>(
		const Scalar& v, const NMTag& tag )
	{
		XYZPel xyz( 0, 0, 0 );
		if( !ColorUtils::XYZFromNM( xyz, tag.nm ) ) {
			return std::make_pair( false, RISEPel( 0, 0, 0 ) );
		}
		xyz = xyz * v;
		// DL-215: Use genuine matrix-only conversion (ColorUtils::XYZtoRec709RGBMatrixOnly)
		// rather than gamut-mapping ColorUtils::XYZtoRec709RGB.  Monochromatic
		// single-wavelength contributions lie on the spectral locus outside the
		// Rec.709 gamut triangle; gamut-mapping each wavelength independently
		// destroys linear superposition and biases the splat layer by ~7-10%.
		return std::make_pair( true, ColorUtils::XYZtoRec709RGBMatrixOnly( xyz ) );
	}

	/// Tag-dispatched media-aware connection transmittance.  Borrows
	/// BDPT's boundary-walking shadow at both Point3+Point3 and
	/// Ray+maxDist call shapes; the latter is needed by env-NEE to
	/// extend the walk to RISE_INFINITY along the sampled sky
	/// direction without overflowing a synthetic far endpoint.
	///
	/// Pel returns the per-channel RISEPel; NM returns a single-
	/// wavelength Scalar at tag.nm.  Both forms are pure throughput
	/// multipliers — the SmallVCM running-quantity recurrence
	/// (dVCM/dVC/dVM) is unchanged because Tr cancels in the MIS pdf
	/// ratio (same Tr appears in both numerator and denominator of
	/// every alternative-strategy probability).
	template<class Tag>
	inline typename SpectralValueTraits<Tag>::value_type
	EvalConnectionTr(
		const BDPTIntegrator& bdpt,
		const Point3& p1, const Point3& p2,
		const IScene& scene, const IRayCaster& caster,
		const IObject* pStartMediumObject, const IMedium* pStartMedium,
		const Tag& tag, const MediumBoundaryHits* boundaries );

	template<>
	inline RISEPel EvalConnectionTr<PelTag>(
		const BDPTIntegrator& bdpt,
		const Point3& p1, const Point3& p2,
		const IScene& scene, const IRayCaster& caster,
		const IObject* pStartMediumObject, const IMedium* pStartMedium,
		const PelTag&, const MediumBoundaryHits* boundaries )
	{
		return bdpt.EvalConnectionTransmittance(
			p1, p2, scene, caster,
			pStartMediumObject, pStartMedium, boundaries );
	}

	template<>
	inline Scalar EvalConnectionTr<NMTag>(
		const BDPTIntegrator& bdpt,
		const Point3& p1, const Point3& p2,
		const IScene& scene, const IRayCaster& caster,
		const IObject* pStartMediumObject, const IMedium* pStartMedium,
		const NMTag& tag, const MediumBoundaryHits* boundaries )
	{
		return bdpt.EvalConnectionTransmittanceNM(
			p1, p2, scene, caster, tag.nm,
			pStartMediumObject, pStartMedium, boundaries );
	}

	template<class Tag>
	inline typename SpectralValueTraits<Tag>::value_type
	EvalConnectionTrRay(
		const BDPTIntegrator& bdpt,
		const Ray& connectionRay, const Scalar maxDist,
		const IScene& scene, const IRayCaster& caster,
		const IObject* pStartMediumObject, const IMedium* pStartMedium,
		const Tag& tag, const MediumBoundaryHits* boundaries );

	template<>
	inline RISEPel EvalConnectionTrRay<PelTag>(
		const BDPTIntegrator& bdpt,
		const Ray& connectionRay, const Scalar maxDist,
		const IScene& scene, const IRayCaster& caster,
		const IObject* pStartMediumObject, const IMedium* pStartMedium,
		const PelTag&, const MediumBoundaryHits* boundaries )
	{
		return bdpt.EvalConnectionTransmittance(
			connectionRay, maxDist, scene, caster,
			pStartMediumObject, pStartMedium, boundaries );
	}

	template<>
	inline Scalar EvalConnectionTrRay<NMTag>(
		const BDPTIntegrator& bdpt,
		const Ray& connectionRay, const Scalar maxDist,
		const IScene& scene, const IRayCaster& caster,
		const IObject* pStartMediumObject, const IMedium* pStartMedium,
		const NMTag& tag, const MediumBoundaryHits* boundaries )
	{
		return bdpt.EvalConnectionTransmittanceNM(
			connectionRay, maxDist, scene, caster, tag.nm,
			pStartMediumObject, pStartMedium, boundaries );
	}
}

VCMIntegrator::VCMIntegrator(
	const unsigned int maxEyeDepth_,
	const unsigned int maxLightDepth_,
	const Scalar requestedMergeRadius_,
	const bool enableVC_,
	const bool enableVM_,
	const StabilityConfig& stabilityConfig_
	) :
	pGenerator( 0 ),
	maxEyeDepth( maxEyeDepth_ ),
	maxLightDepth( maxLightDepth_ ),
	stabilityConfig( stabilityConfig_ ),
	requestedMergeRadius( requestedMergeRadius_ ),
	enableVC( enableVC_ ),
	enableVM( enableVM_ )
{
	pGenerator = new BDPTIntegrator( maxEyeDepth_, maxLightDepth_, stabilityConfig_ );
}

VCMIntegrator::~VCMIntegrator()
{
	safe_release( pGenerator );
}

void VCMIntegrator::SetLightSampler( const LightSampler* pLS )
{
	if( pGenerator ) {
		pGenerator->SetLightSampler( pLS );
	}
}

//////////////////////////////////////////////////////////////////////
// AreaToSolidAngleFactor
//
// Returns the receiving-side Jacobian factor for inverting an
// area-measure PDF back to solid angle at vertex 'v'.
//
//   SURFACE / LIGHT: |cos(theta)| between the surface normal
//     and the direction from the adjacent vertex.
//   MEDIUM:  sigma_t_scalar (replaces |cos| in the area-measure
//     conversion; see Veach thesis Ch. 11).
//   CAMERA:  1.0 (BDPT's pdfRev on the camera vertex uses the
//     generator-side form that cancels to unity).
//
// 'dirFromAdjacent' is the unit direction FROM the adjacent vertex
// TO 'v'.  It is only used for SURFACE/LIGHT cosine computation.
//////////////////////////////////////////////////////////////////////
static inline Scalar AreaToSolidAngleFactor(
	const BDPTVertex& v,
	const Vector3& dirFromAdjacent
	)
{
	if( v.type == BDPTVertex::MEDIUM ) {
		return v.sigma_t_scalar;
	}
	if( v.type == BDPTVertex::CAMERA || v.pEnvLight ) {
		return Scalar( 1 );
	}
	// SURFACE, LIGHT, or anything else with a normal.
	// Inverts the area-pdf back to solid-angle using the GEOMETRIC
	// cosine — must match the forward Jacobian stored as `v.cosAtGen`
	// during BDPT subpath construction (also geometric).  Falls back
	// to shading on legacy / non-mirrored vertices where geomNormal
	// is the (0,0,0) sentinel.
	const Vector3& sideN = ( Vector3Ops::SquaredModulus( v.geomNormal ) > NEARZERO )
		? v.geomNormal : v.normal;
	return fabs( Vector3Ops::Dot( sideN, dirFromAdjacent ) );
}

//////////////////////////////////////////////////////////////////////
// ConvertLightSubpath
//
// The reuse lynchpin.  BDPT's GenerateLightSubpath already produces
// a fully-decorated std::vector<BDPTVertex> that handles media,
// dispersion, BSSRDF entry, delta propagation, and Russian-roulette
// termination.  VCM doesn't re-implement any of that — it just walks
// the array once, inverts the area-measure pdfFwd back to solid
// angle using the cached cosAtGen field, and feeds the SmallVCM
// recurrence in lock-step.
//
// The critical identities:
//
//   bsdfDirPdfW_at_vertex_i = v[i].pdfFwd * distSq / cosAtGen
//     (inverse of BDPTUtilities::SolidAngleToArea applied at
//      generation time to v[i-1]'s outbound solid-angle pdf)
//
//   bsdfRevPdfW_at_vertex_i = v[i].pdfRev * distSq / cosAtGen
//     (pdfRev is populated by BDPT on the previous call when the
//      NEXT vertex is generated — the "retroactive" fill)
//
// One special case: the first bounce from a light.  SmallVCM's
// geometric update gates on "pathLength > 1 || isFiniteLight", i.e.
// the distance^2 factor is SKIPPED when the light is infinite
// (environment). IsInfiniteLight() records that endpoint measure.
//
// Vertex types handled:
//
//   v[0] = LIGHT      -> InitLight(...)
//   v[i] = SURFACE    -> geometric + bsdf-sampling update
//   v[i] = MEDIUM     -> medium vertices have cosAtGen == 0 as a
//                        sentinel; we do NOT invert their PDF nor
//                        push them to the store (surface-only
//                        merging).  The recurrence quantities are
//                        left unchanged across the medium vertex —
//                        this is an approximation documented in the
//                        plan's "medium support deferred" note.
//   v[i] = CAMERA     -> never appears on a light subpath
//
// BSSRDF re-entry vertices (DL-317): a path through a subsurface jump
// is owned by the EYE-sampled jump whenever the eye walk can generate a
// strategy for it, and that depends on the eye walk's depth caps and the
// eye part of the path (DL-380).  So every vertex past a light-side
// entry is converted and stored, carrying the jump's cover
// (kLVF_JumpCover), and the splat / connection / merge sites decide per
// strategy through BDPTUtilities::LightJumpPartition.
//////////////////////////////////////////////////////////////////////
bool VCMIntegrator::SeeThroughLive( const IRayCaster& caster )
{
	const RayCaster* pRC = dynamic_cast<const RayCaster*>( &caster );
	return pRC && pRC->DeltaPassThroughShadowsActive();
}

void VCMIntegrator::ConvertLightSubpath(
	const std::vector<BDPTVertex>& verts,
	const VCMNormalization& norm,
	std::vector<LightVertex>& out,
	std::vector<VCMMisQuantities>* outMisArg,
	const bool seeThroughLive,
	std::vector<VCMStep>* outSteps,
	const BDPTIntegrator* pTypeCapSource
	)
{
	// DL-471: the merge data for per-type caps, stamped only when a cap can
	// bind (it is O(k) per stored vertex).
	const BDPTUtilities::BounceTypeCaps typeCaps = pTypeCapSource ?
		VCMBounceTypeCaps( *pTypeCapSource ) : BDPTUtilities::BounceTypeCaps();
	const std::size_t n = verts.size();
	if( n == 0 ) {
		return;
	}
	// DL-470: the step records are read from the per-record array, so
	// keep one even when the caller did not ask for it.
	static thread_local std::vector<VCMMisQuantities> stepScratchMis;
	std::vector<VCMMisQuantities>* outMis = outMisArg ? outMisArg : ( outSteps ? &stepScratchMis : 0 );
	const std::size_t outStart = out.size();
	if( outMis ) {
		outMis->assign( n, VCMMisQuantities() );
	}

	VCMMisQuantities mis;
	VCMTransfer xfer;	// DL-467: (dVC, dVM) step since the previous record
	// DL-380: the light-side jump covers, stamped on every stored vertex
	// so a merge can decide the partition against its own eye part.
	static thread_local BDPTUtilities::LightJumpPartition partition;
	partition.Build( verts, MergingActive( norm ), seeThroughLive );

	for( std::size_t i = 0; i < n; i++ )
	{
		const BDPTVertex& v = verts[i];

		//
		// Initialization at the light endpoint.
		//
		if( i == 0 )
		{
			if( v.type != BDPTVertex::LIGHT ) {
				// Malformed subpath — abandon.
				if( outMis ) outMis->clear();
				return;
			}

			// Root marginal and joint emission use the same selected
			// light measure. Infinite roots use angular direct density;
			// their conditional first target is a parallel projection.
			const bool isFinite = !v.pEnvLight;
			mis = InitLight(
				v.pdfFwd,
				v.emissionPdfW,
				v.cosAtGen,
				isFinite,
				v.isDelta,
				norm );
			xfer.StampAndRestart( mis );
			if( outMis ) (*outMis)[0] = mis;
			continue;
		}

		//
		// Non-endpoint vertices: geometric update, then, if this
		// isn't the tail vertex, a BSDF-sampling update.
		//

		// BSSRDF re-entry vertex (DL-317, see the barrier comment near
		// the top of this file): zero state at the entry (never stored
		// for merging), then the light-entry onward update.  DL-380:
		// whether the light family keeps a path through this jump
		// depends on the eye walk's depth caps AND on the eye part of the
		// path, so it is decided per strategy (splat / connection /
		// merge) through `partition`; everything past the entry is
		// converted and stored with the jump's cover stamped on it.
		if( v.isBSSRDFEntry ) {
			mis = BSSRDFEntryVertexState();
			xfer.Reset( mis );
			xfer.StampAndRestart( mis );
			if( outMis ) (*outMis)[i] = mis;
			mis = ApplyLightEntryOnwardUpdate( verts, i, norm );
			xfer.Reset( mis );
			continue;
		}

		// Skip vertices that lack a valid area-measure conversion
		// factor.
		//
		// MEDIUM vertices ARE propagated through both the geometric
		// update (using sigma_t_scalar in place of |cos|) and the
		// phase-function sampling update (using AreaToSolidAngleFactor
		// on adjacent vertices for pdf inversion).  Since DL-469 they
		// are stored (flagged kLVF_IsMedium) for the volume merge.
		//
		// IMPORTANT: we DO NOT skip on `pdfFwd <= 0`.  BDPT sets
		// `pdfFwd = 0` as the Veach "delta transparency" marker on
		// any vertex that was arrived at via a specular scatter —
		// typical for the diffuse receiver of a glass/mirror
		// caustic chain.  Skipping those vertices here would drop
		// every post-specular light vertex from the store, making
		// VM unable to catch caustics at all.
		const bool isMedium = ( v.type == BDPTVertex::MEDIUM );
		const bool skipRecurrence = ( v.type != BDPTVertex::SURFACE && !isMedium );

		// Surface vertices use cosAtGen; medium vertices use
		// sigma_t_scalar (the area-measure Jacobian factor).
		// Both must be positive for the geometric update.
		const Scalar cosFix = isMedium ? v.sigma_t_scalar : v.cosAtGen;
		if( skipRecurrence || cosFix <= 0 ) {
			xfer.StampAndRestart( mis );
			if( outMis ) (*outMis)[i] = mis;
			continue;
		}

		// Reconstruct the solid-angle bsdf pdfs from the stored
		// area-measure fields using the cached receiving-side
		// cosine at this vertex.  Inverts
		// BDPTUtilities::SolidAngleToArea.
		//
		// Note: Vector3Ops::mkVector3(a, b) returns a - b (yes,
		// really — the arg names in the prototype are misleading).
		// So to get "direction FROM prev TO current" we pass the
		// current position first.
		const BDPTVertex& prev = verts[i - 1];
		const Vector3 step = Vector3Ops::mkVector3( v.position, prev.position );
		const Scalar distSq = Vector3Ops::SquaredModulus( step );
		if( distSq <= 0 ) {
			xfer.StampAndRestart( mis );
			if( outMis ) (*outMis)[i] = mis;
			continue;
		}

		// A parallel environment emission has no first-edge r² factor.
		const bool applyDistSqToDVCM = !(i == 1 && prev.pEnvLight);
		mis = ApplyGeometricUpdate( mis, distSq, cosFix, applyDistSqToDVCM );
		xfer.ComposeGeometric( cosFix );

		// DL-424: the first vertex D past a straight chain of thin-weave
		// gap draws S1..Sk from a delta-position light L is also reached
		// by the see-through NEE from the eye (EvaluateNEEImpl).  The
		// specular update at each gap zeroed dVCM -- the NEE term -- so
		// it is rebuilt here as if the light had emitted straight to D
		// with its direction density scaled by the gaps' pseudo-
		// probabilities (BDPTVertex::passThroughProb; the NEE side scales
		// its own emission density by the shadow walk's identical
		// product):  dVCM = (directPdfA / (emissionPdfW * prod P)) *
		// |L - D|^2 / cos_D,  InitLight followed by the geometric update
		// over the whole segment.  dVC and dVM stay 0 (delta root).  The
		// recurrence carries the term to every later vertex, so splats,
		// interior connections and merges all count the see-through.
		if( seeThroughLive && i >= 2 && verts[0].type == BDPTVertex::LIGHT && verts[0].isDelta &&
			verts[0].pLight && !verts[0].pEnvLight && verts[0].emissionPdfW > 0 &&
			BDPTUtilities::DeltaPassThroughChainToRoot( verts, i ) )
		{
			Scalar prob = 1;
			for( std::size_t q = 1; q < i; q++ ) {
				prob *= verts[q].passThroughProb;
			}
			const Scalar distLDSq = Vector3Ops::SquaredModulus(
				Vector3Ops::mkVector3( v.position, verts[0].position ) );
			if( prob > 0 && distLDSq > 0 ) {
				mis.dVCM = ( verts[0].pdfFwd / ( verts[0].emissionPdfW * prob ) ) * distLDSq / cosFix;
			}
		}

		xfer.StampAndRestart( mis );
		if( outMis ) (*outMis)[i] = mis;

		// Medium vertices: geometric update applied above.  Store for
		// the volume merge (DL-469) and apply the phase-function
		// sampling update so dVCM/dVC/dVM are correct at the next
		// vertex.  Phase functions are never delta, so we always use
		// the non-specular branch.
		if( isMedium ) {
			// DL-469: stored for the volume merge (no other merge reads it),
			// with probability q (memory bound; throughput / q below, and
			// the MIS factor carries q -- VCMNormalization).
			if( norm.mVolumeNormalization > 0 && v.isConnectible &&
				VolumeStoreAccepted( v.position, static_cast<unsigned int>( i ), norm ) )
			{
				LightVertex lv;
				lv.ptPosition = v.position;
				lv.plane      = 0;
				lv.flags      = kLVF_IsConnectible | kLVF_IsMedium;
				lv.pathLength = static_cast<unsigned short>( i );
				if( typeCaps.active ) {	// DL-471
					BDPTUtilities::LightPrefixTypeCounts( verts.data(), static_cast<unsigned int>( i ), lv.capCounts );
					if( BDPTUtilities::LightPrefixNeedsTypeSplit( verts.data(), static_cast<unsigned int>( i ), typeCaps ) ) {
						lv.flags |= kLVF_TypeSplitPrefix;
					}
				}
				lv.volumeBounces = v.volumeBounces;
				{
					const unsigned int ls = partition.SurfaceCount( i );
					lv.lightSurface = static_cast<unsigned short>( ls > 65535u ? 65535u : ls );
				}
				{
					// DL-380: as at a surface vertex (below).
					const BDPTUtilities::LightJumpCover& c = partition.Cover( i );
					if( c.exists ) {
						lv.flags |= kLVF_JumpCover;
						if( c.escape ) lv.flags |= kLVF_JumpCoverEscape;
						const long long need = static_cast<long long>( partition.SurfaceCount( i ) ) - 1 - c.surfaceBefore;
						lv.jumpCoverSurface = static_cast<unsigned short>( need < 0 ? 0 : ( need > 65535 ? 65535 : need ) );
						const unsigned int vol = v.volumeBounces >= c.volumeBefore ? v.volumeBounces - c.volumeBefore : 0u;
						lv.jumpCoverVolume = static_cast<unsigned short>( vol > 65535u ? 65535u : vol );
					}
				}
				lv.normal     = v.normal;
				lv.geomNormal = v.geomNormal;
				lv.wi = step * ( Scalar( 1 ) / std::sqrt( distSq ) );
				lv.pMaterial  = 0;
				lv.pObject    = v.pMediumObject;
				lv.throughput = v.throughput * ( Scalar( 1 ) / norm.mVolumeStoreProbability );
				lv.throughputSpectrum = LightThroughputSpectrum( lv.throughput );
				lv.vColor     = RISEPel( 0, 0, 0 );
				lv.mis        = mis;
				out.push_back( lv );
			}
			if( i + 1 < n )
			{
				const BDPTVertex& next = verts[i + 1];
				const Vector3 nextStep = Vector3Ops::mkVector3( next.position, v.position );
				const Scalar nextDistSq = Vector3Ops::SquaredModulus( nextStep );
				if( nextDistSq > 0 && next.pdfFwd > 0 )
				{
					const Scalar nextDist = std::sqrt( nextDistSq );
					const Vector3 wo = nextStep * ( Scalar( 1 ) / nextDist );
					const Scalar cosThetaOutMed = v.sigma_t_scalar;

					const Scalar nextFactor = AreaToSolidAngleFactor( next, -wo );
					const Scalar bsdfDirPdfW = ( nextFactor > 0 )
						? next.pdfFwd * (next.pEnvLight ? Scalar(1) : nextDistSq) / nextFactor : Scalar( 0 );

					const Scalar invDist = ( distSq > 0 ) ? ( Scalar( 1 ) / std::sqrt( distSq ) ) : Scalar( 0 );
					const Vector3 dirPrevToCur = step * invDist;
					const Scalar prevFactor = AreaToSolidAngleFactor( prev, dirPrevToCur );
					const Scalar bsdfRevPdfW = ( prev.pdfRev > 0 && prevFactor > 0 )
						? prev.pdfRev * (prev.pEnvLight ? Scalar(1) : distSq) / prevFactor : Scalar( 0 );

					// DL-469: the merge at a medium vertex is the volume merge.
					const VCMNormalization localNorm = VCMIntegrator::BoundaryVolumeNormalization(norm, v);
					xfer.ComposeBsdf( mis, cosThetaOutMed, bsdfDirPdfW, bsdfRevPdfW, false, localNorm, true );
					mis = ApplyBsdfSamplingUpdate(
						mis, cosThetaOutMed, bsdfDirPdfW, bsdfRevPdfW,
						false, localNorm, true );
				}
			}
			continue;
		}

		//
		// Emit a LightVertex record into 'out' BEFORE the
		// BSDF-sampling update, because the store is supposed to
		// hold the running quantities at the vertex being merged
		// — the SmallVCM merge formula reads the same "after
		// geometric update" state.  The post-bsdf update
		// prepares dVCM/dVC/dVM for the NEXT vertex, not for
		// this one.
		//
		// Standard SmallVCM stores at every connectible (non-delta)
		// surface vertex.  Filtering the store to post-specular
		// only (caustic-only PM) was tried and produced ~50% too-
		// dim indirect / caustic regions in glass-heavy scenes —
		// because the SmallVCM MIS formula assumes merge is a
		// valid strategy at every non-delta surface, and removing
		// deposits without a matching MIS correction leaves the
		// merge weight < 1 on SDS paths that only VM can sample.
		// Keep unfiltered deposits; if splotches become a problem,
		// tune merge radius or light-subpath count instead.
		if( v.isConnectible )
		{
			LightVertex lv;
			lv.ptPosition = v.position;
			lv.plane      = 0;
			lv.flags      = 0;
			if( v.isDelta          ) lv.flags |= kLVF_IsDelta;
			if( v.isConnectible    ) lv.flags |= kLVF_IsConnectible;
			if( v.isBSSRDFEntry    ) lv.flags |= kLVF_IsBSSRDFEntry;
			if( v.bHasVertexColor  ) lv.flags |= kLVF_HasVertexColor;
			lv.pathLength = static_cast<unsigned short>( i );
			if( typeCaps.active ) {	// DL-471
				BDPTUtilities::LightPrefixTypeCounts( verts.data(), static_cast<unsigned int>( i ), lv.capCounts );
				if( BDPTUtilities::LightPrefixNeedsTypeSplit( verts.data(), static_cast<unsigned int>( i ), typeCaps ) ) {
					lv.flags |= kLVF_TypeSplitPrefix;
				}
			}
			lv.volumeBounces = v.volumeBounces;
			{
				const unsigned int ls = partition.SurfaceCount( i );
				lv.lightSurface = static_cast<unsigned short>( ls > 65535u ? 65535u : ls );
			}
			{
				// DL-380: a merge AT verts[i] has D = S_eye + L(i) - 1
				// (the shared vertex counts once); store what the eye
				// walk would need beyond its own S_eye.
				const BDPTUtilities::LightJumpCover& c = partition.Cover( i );
				if( c.exists ) {
					lv.flags |= kLVF_JumpCover;
					if( c.escape ) lv.flags |= kLVF_JumpCoverEscape;
					const long long need = static_cast<long long>( partition.SurfaceCount( i ) ) - 1 - c.surfaceBefore;
					lv.jumpCoverSurface = static_cast<unsigned short>( need < 0 ? 0 : ( need > 65535 ? 65535 : need ) );
					const unsigned int vol = v.volumeBounces >= c.volumeBefore ? v.volumeBounces - c.volumeBefore : 0u;
					lv.jumpCoverVolume = static_cast<unsigned short>( vol > 65535u ? 65535u : vol );
				}
			}
			lv.normal     = v.normal;
			lv.geomNormal = v.geomNormal;
			// Direction FROM the previous vertex TO this one.
			// At merge time the BSDF at the eye-side vertex is
			// evaluated with wi = -lv.wi so we store the
			// arrival direction here.
			if( distSq > 0 ) {
				const Scalar d = std::sqrt( distSq );
				lv.wi = step * ( Scalar( 1 ) / d );
			} else {
				lv.wi = Vector3( 0, 0, 0 );
			}
			lv.pMaterial  = v.pMaterial;
			lv.pObject    = v.pObject;
			lv.throughput = v.throughput;
            // The camera endpoint already realizes surface coverage and mix
            // leaf selection.  The photon store estimates incident flux
            // CONDITIONED on that endpoint, so undo this photon's deposit
            // probability `a * q` once (Round 3 P1-1).  The continuing light
            // subpath and shared MIS partition remain unchanged.
            const Scalar depositProb = v.acceptedAlphaCoverage * v.mixConnectible;
            if( depositProb <= NEARZERO ) {
                continue;
            }
            lv.throughput = lv.throughput * ( Scalar( 1 ) / depositProb );
			// Cache the NM-merge spectrum at deposit time -- see
			// LightVertex::throughputSpectrum's comment
			// (VCMLightVertex.h) and LightThroughputSpectrum's comment
			// above.
			lv.throughputSpectrum = LightThroughputSpectrum( lv.throughput );
			lv.vColor     = v.vColor;
			lv.mis        = mis;
			out.push_back( lv );
		}

		// BSDF-sampling update: prepare (dVCM, dVC, dVM) for the
		// NEXT vertex.  Requires the onward direction, which is
		// only available if a next vertex exists in the array.
		if( i + 1 < n )
		{
			const BDPTVertex& next = verts[i + 1];
			// Direction FROM v TO next: mkVector3(next, v).
			const Vector3 nextStep = Vector3Ops::mkVector3( next.position, v.position );
			const Scalar nextDistSq = Vector3Ops::SquaredModulus( nextStep );
			if( nextDistSq <= 0 ) {
				continue;
			}
			const Scalar nextDist = std::sqrt( nextDistSq );
			const Vector3 wo = nextStep * ( Scalar( 1 ) / nextDist );
			// The recurrence tracks geometric area densities. The BSDF PDF
		// already contains its shading-frame sampling distribution.
		const Scalar cosThetaOut = AreaToSolidAngleFactor( v, wo );

			// DL-126.  `v.isDelta` used to be the sole gate here, but a
			// vertex can also have NO finite solid-angle density for an
			// entirely different reason: its material has no BSDF at all
			// (`!v.isConnectible` -- `biospec_skin_material` /
			// `generic_human_tissue_material`, whose SPFs report an
			// already-integrated `kray` and never populate `.pdf`, so
			// `next.pdfFwd` downstream is the Veach "delta transparency"
			// marker 0 regardless of how this branch is taken -- see
			// `BDPTIntegrator.cpp`'s `nullBSDFContinuation`).  Before this
			// fix such a vertex fell into the NON-specular branch below,
			// which reads `next.pdfFwd` and silently `continue`s (no
			// update at all) once it finds that zero -- leaving `mis`
			// frozen at its PRE-vertex state instead of reflecting the
			// propagation through this vertex, which starves the
			// downstream S0/S1 formulas of the `cosThetaOut` factor and
			// under-weights the only strategy such a vertex can support
			// (measured: VCM read 1.6% of PT's mean on a
			// `biospec_skin_material` receiver + mesh emitter scene,
			// `tests/VCMStrategyBalanceTest.cpp`'s DL-126 topology).
			// Treat it exactly like a delta lobe: no finite SA density to
			// reserve MIS mass with, but the running dVC/dVM chain must
			// still propagate through the `cosThetaOut` factor so a LATER
			// connectible vertex's weight is computed correctly.
			if( v.isDelta || !v.isConnectible ) {
				// Specular scatter (or a null-BSDF opaque continuation) at
				// this vertex.  The SmallVCM specular branch of
				// ApplyBsdfSamplingUpdate needs ONLY cosThetaOut — it
				// ignores bsdfDirPdfW / bsdfRevPdfW because those are
				// either Dirac distributions or, here, densities this
				// material simply does not track, neither of which
				// contribute a finite solid-angle pdf.  Crucially, we
				// MUST still apply this update so that dVCM is zeroed
				// (the SmallVCM specular transparency convention),
				// otherwise the downstream merge/connection weights at
				// post-specular vertices are wildly overestimated.
				xfer.ComposeBsdf( mis, cosThetaOut, Scalar( 0 ), Scalar( 0 ), true, norm );
				mis = ApplyBsdfSamplingUpdate(
					mis,
					cosThetaOut,
					Scalar( 0 ),	// bsdfDirPdfW unused in specular branch
					Scalar( 0 ),	// bsdfRevPdfW unused in specular branch
					true,
					norm );
				continue;
			}

			// Non-specular BSDF update.  Requires the area-measure
			// forward pdf stored on the NEXT vertex, which is only
			// valid if THIS vertex was sampled non-specularly
			// (otherwise BDPT stores next.pdfFwd = 0 as the Veach
			// delta-transparency marker).
			if( next.pdfFwd <= 0 ) {
				continue;
			}
			// AreaToSolidAngleFactor handles SURFACE (cosAtGen),
			// MEDIUM (sigma_t_scalar), and CAMERA (1.0).
			const Vector3 dirCurToNext = wo;  // already unit from above
			const Scalar nextFactor = AreaToSolidAngleFactor( next, -dirCurToNext );
			if( nextFactor <= 0 ) {
				continue;
			}
			const Scalar bsdfDirPdfW_out = next.pdfFwd * (next.pEnvLight ? Scalar(1) : nextDistSq) / nextFactor;

			// Reverse bsdf pdf at THIS vertex for the direction
			// back toward 'prev'.  prev.pdfRev is in area measure
			// at 'prev'; invert with the outgoing-side Jacobian
			// factor at 'prev' for the direction prev→v.
			const Scalar invDist = ( distSq > 0 ) ? ( Scalar( 1 ) / std::sqrt( distSq ) ) : Scalar( 0 );
			const Vector3 dirPrevToCur = step * invDist;
			const Scalar prevFactor = AreaToSolidAngleFactor( prev, dirPrevToCur );

			Scalar bsdfRevPdfW_out = 0;
			if( prev.pdfRev > 0 && prevFactor > 0 ) {
				bsdfRevPdfW_out = prev.pdfRev * (prev.pEnvLight ? Scalar(1) : distSq) / prevFactor;
			}

			xfer.ComposeBsdf( mis, cosThetaOut, bsdfDirPdfW_out, bsdfRevPdfW_out, false, norm );
			mis = ApplyBsdfSamplingUpdate(
				mis,
				cosThetaOut,
				bsdfDirPdfW_out,
				bsdfRevPdfW_out,
				false,
				norm );
		}
	}

	// DL-470: keep the subpath's records 0..kmax (kmax = the deepest
	// vertex stored from it) for the merge's light-side window
	// (EvaluateMergesImpl, MergeLightSideWindow).
	if( outSteps && outMis && outMis->size() == n && out.size() > outStart ) {
		std::size_t kmax = 0;
		for( std::size_t q = outStart; q < out.size(); q++ ) {
			kmax = std::max<std::size_t>( kmax, out[q].pathLength );
		}
		const std::size_t base = outSteps->size();
		bool representable = kmax < n && base < static_cast<std::size_t>( kLightVertexNoSteps );
		for( std::size_t q = 0; representable && q <= kmax; q++ ) {
			const VCMMisQuantities& r = (*outMis)[q];
			representable = VCMStepRepresentable( r.xf ) && VCMStepRepresentable( r.xgVC ) &&
				VCMStepRepresentable( r.xgVM );
		}
		if( representable ) {
			for( std::size_t q = 0; q <= kmax; q++ ) {
				VCMStep st;
				st.xf = static_cast<float>( (*outMis)[q].xf );
				st.xgVC = static_cast<float>( (*outMis)[q].xgVC );
				st.xgVM = static_cast<float>( (*outMis)[q].xgVM );
				const BDPTVertex& vq = verts[q];
				if( q == 0 ) {
					st.kind = ( vq.type == BDPTVertex::LIGHT && vq.pEnvLight )
						? static_cast<unsigned char>( kVCMStepEscape ) : static_cast<unsigned char>( kVCMStepSurface );
				} else if( BDPTUtilities::CountsAsSurfaceHit( vq ) ) {
					st.kind = kVCMStepSurface;
				} else if( vq.type == BDPTVertex::MEDIUM ) {
					st.kind = kVCMStepMedium;
				}
				if( q > 0 && vq.isBSSRDFEntry ) {
					st.kind |= kVCMStepEntry;
				}
				outSteps->push_back( st );
			}
			for( std::size_t q = outStart; q < out.size(); q++ ) {
				out[q].stepBase = static_cast<unsigned int>( base );
			}
		}
	}
}

//////////////////////////////////////////////////////////////////////
// EvaluateS0 — eye path hits emitter directly
//
// Iterates every eye vertex at index i >= 1 (t = i+1 >= 2 in
// SmallVCM notation) that is a non-delta SURFACE carrying an
// IEmitter material.  For each such vertex, evaluates the
// SmallVCM MIS weight (balance heuristic via VCMMis) using the running quantities
// eyeMis[i] computed in ConvertEyeSubpath:
//
//   directPdfA      = pdfSelect * pdfPosition
//   emissionPdfW    = directPdfA * emissionDirPdfSA
//                     where emissionDirPdfSA is the solid-angle
//                     emission pdf at the emitter toward the
//                     previous eye vertex (matches what BDPT
//                     would compute at the light endpoint)
//   wCamera         = directPdfA * eyeMis[i].dVCM
//                   + emissionPdfW * eyeMis[i].dVC
//   w               = 1 / (1 + wCamera)
//   contribution    += v[i].throughput * Le * w
//
// Delta eye vertices are skipped because the pre-hit BSDF sample
// picked a specular direction and cannot coincide with any explicit
// connection strategy; in SmallVCM the specular branch of the
// recurrence zeros dVCM, so the weight already collapses to 1.
// We still apply the formula uniformly — the specular vertex
// contribution is unchanged by the wCamera=0 collapse.
//////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////
// EvaluateS0Impl — templated body shared by EvaluateS0 and
// EvaluateS0NM.  Tag is PelTag for RGB, NMTag(nm) for spectral.
// See EvaluateS0 docstring above for the algorithm.
//////////////////////////////////////////////////////////////////////
namespace
{
	template<class Tag>
	typename SpectralValueTraits<Tag>::value_type EvaluateS0Impl(
		const BDPTIntegrator& bdpt,
		const IScene& scene,
		const IRayCaster& caster,
		const std::vector<BDPTVertex>& eyeVerts,
		const std::vector<VCMMisQuantities>& eyeMis,
		const Tag& tag
		)
	{
		using Traits = SpectralValueTraits<Tag>;
		typename Traits::value_type total = Traits::zero();

		if( eyeVerts.size() != eyeMis.size() || eyeVerts.size() < 2 ) {
			return total;
		}

		const LightSampler* pLS = caster.GetLightSampler();
		if( !pLS ) {
			return total;
		}

		const ILuminaryManager* pLumMgr = caster.GetLuminaries();
		const LuminaryManager* pLumManager = dynamic_cast<const LuminaryManager*>( pLumMgr );
		LuminaryManager::LuminariesList emptyList;
		const LuminaryManager::LuminariesList& luminaries = pLumManager
			? const_cast<LuminaryManager*>( pLumManager )->getLuminaries()
			: emptyList;

		const unsigned int maxVolumeBounce = bdpt.GetStabilityConfig().maxVolumeBounce;
		const VCMDepthCaps depthCaps = MakeVCMDepthCaps( bdpt );	// DL-467
		static thread_local std::vector<VCMWalkCount> s0EyeCount;
		EyePrefixCounts( eyeVerts, s0EyeCount );
		const BDPTUtilities::BounceTypeCaps typeCaps = VCMBounceTypeCaps( bdpt );	// DL-471

		for( std::size_t i = 1; i < eyeVerts.size(); i++ )
		{
			const BDPTVertex& v = eyeVerts[i];
			if( v.volumeBounces > maxVolumeBounce ) {
				continue;
			}
			// DL-471: the eye prefix must be within the per-path per-type
			// caps (the vertex before the emitter is the free x_K), and a
			// path with an undeclared-type vertex at a counted position
			// keeps only the NEE term of wCamera (see "DL-471" above).
			if( typeCaps.active && BDPTUtilities::JoinedTypeCapStatus(
					nullptr, eyeVerts.data(), 0, static_cast<unsigned int>( i + 1 ), typeCaps ) !=
					BDPTUtilities::eTypeCapOK ) {
				continue;
			}
			// (A separate branch below, not a 0/1 factor: under -ffast-math a
			// factor changes the FMA contraction of the unrestricted
			// expression, and a cap-free render must stay bit-identical.)
			const bool s0OnlyNEE = i >= 3 && BDPTUtilities::AnyNeedsTypeSplit(
				eyeVerts.data(), 1, static_cast<unsigned int>( i - 2 ), typeCaps );

			// Env-light escape vertex (Path B, VCM side).  Shares
			// BDPT's GenerateEyeSubpath so the synthetic env vertex
			// pushed at !ri.bHit reaches us automatically.  Uses
			// SmallVCM-style MIS that mirrors the explicit-emitter
			// case at lines ~847-853 — so the weight composes
			// correctly with EvaluateNEE's env branch (which uses
			// the same wLight/wCamera structure).  Without matching
			// MIS structure, env-only scenes double-count by ~30%.
			if( v.type == BDPTVertex::LIGHT && v.pEnvLight ) {
				// Outer loop starts at i = 1, so i - 1 >= 0 always.
				const BDPTVertex& prevEnv = eyeVerts[i - 1];
				// Recover the original escape ray direction from the
				// stored geomNormal (Path B sets geomNormal = -ray.Dir).
				// Computing wiSkyEnv from positions gives the wrong
				// direction when prevEnv is not the immediate scatter
				// origin (adversarial review P1b).
				const Vector3 wiSkyEnv(
					-v.geomNormal.x,
					-v.geomNormal.y,
					-v.geomNormal.z );

				RasterizerState nullRastEnv = {0};
				Ray skyProbeEnv( prevEnv.position, wiSkyEnv );
				const typename Traits::value_type LeEnv =
					EvalEnvRadiance<Tag>( *v.pEnvLight, skyProbeEnv,
						nullRastEnv, tag );
				if( PositiveMagnitude( LeEnv ) <= 0 ) {
					continue;
				}

				// Root angular density and joint angular/disc emission density
				// are the same selected-light densities used by NEE and LT.
				// Direct camera visibility has no competing root connection.
				Scalar weightEnv = Scalar( 1 );
				if( i > 1 ) {
					const Scalar envSelProb = pLS->EnvSelectProbability();
					const Scalar sceneRadius = pLS->GetCachedSceneRadius();
					const Scalar discArea = ( sceneRadius > 0 ) ?
						( PI * sceneRadius * sceneRadius ) : Scalar( 0 );
					const EnvironmentSampler* pES = pLS->GetEnvironmentSampler();
					const Scalar pdfEnvSA = ( pES ) ? pES->Pdf( wiSkyEnv ) : Scalar( 0 );
					const Scalar directPdfA = ( discArea > 0 ) ?
						( envSelProb * pdfEnvSA ) : Scalar( 0 );
					const Scalar emissionPdfW = discArea > 0 ? envSelProb * pdfEnvSA / discArea : Scalar(0);
					// DL-467: the emitter hit is the light root (free);
					// deeper levels hand eye vertices to the light walk.
					const VCMWindowed envWin = EyeSideWindow( eyeVerts, eyeMis, i, VCMWalkCount(), true, depthCaps,
						EyeHandedCount( s0EyeCount, i, true ) );
					const Scalar wCameraEnvJoint = s0OnlyNEE ?
						directPdfA * envWin.mis.dVCM :
						directPdfA * envWin.mis.dVCM +
						emissionPdfW * envWin.mis.dVC;
					const Scalar wCameraEnv = ( envSelProb > 0 ) ?
						wCameraEnvJoint : Scalar( 0 );
					weightEnv = Scalar( 1 ) /
						( VCMMis( Scalar( 1 ) ) + VCMMis( wCameraEnv ) );
				}
				total = total + ( VertexThroughput<Tag>( v, tag ) * LeEnv * weightEnv );
				continue;
			}

			if( v.type != BDPTVertex::SURFACE || !v.pMaterial || !v.pObject ) {
				continue;
			}

			const IEmitter* pEmitter = v.pMaterial->GetEmitter();
			if( !pEmitter ) {
				continue;
			}

			const BDPTVertex& prev = eyeVerts[i - 1];
			Vector3 woFromEmitter = Vector3Ops::mkVector3( prev.position, v.position );
			const Scalar d = Vector3Ops::Magnitude( woFromEmitter );
			if( d <= 0 ) {
				continue;
			}
			woFromEmitter = woFromEmitter * ( Scalar( 1 ) / d );

			// Use PathVertexEval::PopulateRIGFromVertex to mirror every
			// surface-state field — without this, emissive painters bound
			// to TEXCOORD_1 (or any non-default UV) silently sample at
			// (0,0) on VCM's (s=0) emitter strategy.  See the contract
			// block at PathVertexEval.h.
			RayIntersectionGeometric rig( Ray( v.position, woFromEmitter ), nullRasterizerState );
			PathVertexEval::PopulateRIGFromVertex( v, rig );
			// Emitter takes the GEOMETRIC normal — see PT/EmissionShaderOp
			// for rationale (LambertianEmitter `Dot(out, N) > 0` is a
			// face-orientation test).
			const typename Traits::value_type Le =
				EvalEmitterRadiance<Tag>( *pEmitter, rig, woFromEmitter, v.geomNormal, tag );
			if( PositiveMagnitude( Le ) <= 0 ) {
				continue;
			}

			// Mirror BDPT (BDPTIntegrator.cpp ~line 3097): an emitter whose
			// geometry cannot be NEE-sampled -- zero sampling area, no
			// directly-owned geometry at all (e.g. a csg_object -- see
			// LuminaryManager::AddToLuminaryList), or a withdrawn capability
			// (CanBeAreaLight() false, e.g. an SDF with a proven missed-
			// feature cell) -- has NO competing light-sampling strategy.
			// Its light pdf is ZERO and the camera/BSDF-hit emission must
			// flow through at FULL weight.  The previous `area <= 0 ->
			// continue` DROPPED the emission: a zero-sampling-area emissive
			// SDF sphere-traced visibly under PT/BDPT but rendered BLACK
			// under VCM (2026-06-11 review P2).  pdfSelect is already 0 for
			// refused (unregistered) luminaries; the explicit gate keeps the
			// intent readable and guards the 1/area divide.
			//
			// CRASH FIX (2026-07-31 fix round 2): pEmitGeom is checked BEFORE
			// GetArea() is ever called (was checked after, with an inverted
			// `!pEmitGeom || ...` OR -- moot in practice because
			// Object::GetArea()'s base-layer null guard makes area==0 for a
			// null-geometry object, and `area > 0 &&` already short-circuited
			// the old expression to false before the inversion could matter,
			// but the inverted phrasing was still a latent trap for anyone
			// touching the `area > 0` gate later).  This form never calls
			// GetArea() on an object whose geometry is null, matching the
			// null-safety convention now used at every luminary-area call
			// site (LuminaryManager.cpp, EmissionShaderOp.cpp,
			// PathTracingIntegrator.cpp, SubSurfaceScatteringShaderOp.cpp,
			// DonnerJensenSkinSSSShaderOp.cpp).
			const Scalar pdfSelect = pLS->PdfSelectLuminary(
				scene, luminaries, *v.pObject, prev.position, prev.normal );
			const IGeometry* pEmitGeom = v.pObject->GetGeometry();
			const bool emitterNeeSampleable = pEmitGeom && pEmitGeom->CanBeAreaLight() &&
				LightSampler::AreaLightSupportsPoint(*v.pObject,v.position,
					Vector3(v.position.x-prev.position.x,v.position.y-prev.position.y,v.position.z-prev.position.z));
			const Scalar area = emitterNeeSampleable ? v.pObject->GetArea() : Scalar( 0 );
			const Scalar pdfPosition = ( area > 0 ) ? ( Scalar( 1 ) / area ) : Scalar( 0 );
			const Scalar directPdfA = pdfSelect * pdfPosition;

			// Emission pdf area-Jacobian uses GEOMETRIC normal — the
			// Lambertian emitter's directional pdf is `cosThetaG / PI`
			// where cosThetaG is measured against the actual face.
			//
			// DL-320: `LightSampler::SampleLight` emits a double-sided
			// emitter's light subpaths from either face with probability 1/2,
			// so its directional density is |cos|/(2 pi); `v.geomNormal` is
			// the ray-facing normal here, and the one-sided expression would
			// claim twice that for the back face.
			const Scalar emissionDirPdfSA = EmitterSides::CosineEmissionPdf(
				LightSampler::LuminaryIsTwoSided( v.pObject ), v.geomNormal, woFromEmitter );
			const Scalar emissionPdfW = directPdfA * emissionDirPdfSA;

			// SmallVCM: path length 1 (eye ray directly hits emitter) has
			// no competing strategies.  NEE (s=1, t=1) cannot generate it
			// because there is no intermediate eye vertex to sample from;
			// the LIGHT-endpoint-to-camera splat (s=1, t=1) is skipped in
			// SplatLightSubpathToCamera for the same reason; and the
			// merging strategy has zero probability since photons emitted
			// from a light never land on the emitter surface.  Returning
			// full radiance with weight=1 is the unique unbiased estimator.
			//
			// Without this gate, naive balance-heuristic MIS downweights
			// s=0 by wCamera = directPdfA * dVCM > 0 even though no other
			// strategy exists, producing a systematically dim emitter.
			// Matches SmallVCM GetLightRadiance: `if (mPathLength == 1)
			// return radiance;` — see vertexcm.hxx.
			Scalar weight;
			if( i == 1 ) {
				weight = Scalar( 1 );
			} else {
				// NEE and LT sample the selected light; the eye-hit strategy
				// does not. Dividing these joint densities by selection
				// would reserve mass for the wrong alternative path density.
				// DL-467: see the environment branch above.
				const VCMWindowed s0Win = EyeSideWindow( eyeVerts, eyeMis, i, VCMWalkCount(), true, depthCaps,
					EyeHandedCount( s0EyeCount, i, true ) );
				const Scalar wCameraJoint = s0OnlyNEE ?
					directPdfA * s0Win.mis.dVCM :
					directPdfA * s0Win.mis.dVCM + emissionPdfW * s0Win.mis.dVC;
				const Scalar wCamera = ( pdfSelect > 0 ) ?
					wCameraJoint : Scalar( 0 );
				weight = Scalar( 1 ) / ( VCMMis( Scalar( 1 ) ) + VCMMis( wCamera ) );
			}

			total = total + ( VertexThroughput<Tag>( v, tag ) * Le * weight );
		}

		return total;
	}
}

RISEPel VCMIntegrator::EvaluateS0(
	const IScene& scene,
	const IRayCaster& caster,
	const std::vector<BDPTVertex>& eyeVerts,
	const std::vector<VCMMisQuantities>& eyeMis,
	const VCMNormalization& /*norm*/
	) const
{
	return EvaluateS0Impl<PelTag>( *pGenerator, scene, caster, eyeVerts, eyeMis, PelTag{} );
}

//////////////////////////////////////////////////////////////////////
// EvaluateNEE — per-vertex next event estimation (s=1)
//
// Mirrors BDPT's s=1 strategy but samples a FRESH light per eye
// vertex (SmallVCM convention), not reusing the one already sampled
// at the start of the light subpath.  The SmallVCM MIS weights
// accumulate over the shared dVCM/dVC values stored in eyeMis.
//
// Per eye vertex at index i (t = i+1 >= 2):
//   if eye vertex is non-delta SURFACE with a valid BSDF:
//     sample a light via pLightSampler->SampleLight
//     shadow-test the connection
//     evaluate Le, BSDF, geometric term
//     compute forward / reverse bsdf pdfs via PathVertexEval
//     build SmallVCM weight  (wLight + 1 + wCamera)^{-1}
//     accumulate v.throughput * fEye * Le * Tr * (G / pdfLightArea) * w
//
// For v1 we leave connection transmittance Tr at 1 (the eye vertex's
// medium is assumed not to occlude the NEE segment); Step 5's
// integration of null-scattering volumes is deferred per the plan.
//////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////
// EvaluateNEEImpl — templated body shared by EvaluateNEE and
// EvaluateNEENM.  See EvaluateNEE documentation above for the
// algorithm.  The only Pel/NM differences resolved by Tag dispatch
// are (a) Le from ILight (Pel via emittedRadiance, NM via the
// wavelength-aware emittedRadianceNM -- Stage C slice 2),
// (b) Le from IEmitter (Pel/NM via virtuals), (c) BSDF evaluation at
// the eye vertex, and (d) throughput field selection.
//////////////////////////////////////////////////////////////////////
namespace
{
	template<class Tag>
	typename SpectralValueTraits<Tag>::value_type EvaluateNEEImpl(
		const IScene& scene,
		const IRayCaster& caster,
		const BDPTIntegrator& bdpt,
		ISampler& sampler,
		const std::vector<BDPTVertex>& eyeVerts,
		const std::vector<VCMMisQuantities>& eyeMis,
		const VCMNormalization& norm,
		const Tag& tag
		)
	{
        MediumBoundaryHits boundaryHits;
    const bool sceneAlpha = caster.GetLightSampler() && caster.GetLightSampler()->SceneHasAlphaCoverage();
		using Traits = SpectralValueTraits<Tag>;
		typename Traits::value_type total = Traits::zero();

		if( eyeVerts.size() != eyeMis.size() || eyeVerts.size() < 2 ) {
			return total;
		}

		const LightSampler* pLS = caster.GetLightSampler();
		if( !pLS ) {
			return total;
		}

		const ILuminaryManager* pLumMgr = caster.GetLuminaries();
		const LuminaryManager* pLumManager = dynamic_cast<const LuminaryManager*>( pLumMgr );
		LuminaryManager::LuminariesList emptyList;
		const LuminaryManager::LuminariesList& luminaries = pLumManager
			? const_cast<LuminaryManager*>( pLumManager )->getLuminaries()
			: emptyList;
		const bool seeThroughLive = VCMIntegrator::SeeThroughLive( caster );	// DL-424
		const VCMDepthCaps depthCaps = MakeVCMDepthCaps( bdpt );	// DL-467
		static thread_local std::vector<VCMWalkCount> neeEyeCount;	// eye-walk counts of eyeVerts[1..i]
		EyePrefixCounts( eyeVerts, neeEyeCount );
		const BDPTUtilities::BounceTypeCaps typeCaps = VCMBounceTypeCaps( bdpt );	// DL-471

		for( std::size_t i = 1; i < eyeVerts.size(); i++ )
		{
			const BDPTVertex& v = eyeVerts[i];
			if( v.contactCovered ) {
				continue;	// DL-408: a contact-covered SSS exit's connections are occluded (BDPTVertex::contactCovered).
			}
			if( v.volumeBounces > bdpt.GetStabilityConfig().maxVolumeBounce ) {
				continue;
			}
			// DL-471: s = 1, the eye endpoint is the free x_K.  A path with
			// an undeclared-type vertex at a counted position competes
			// with the emitter hit only (wCamera, including the merge at
			// this vertex, dropped; see "DL-471").
			if( typeCaps.active && BDPTUtilities::JoinedTypeCapStatus(
					nullptr, eyeVerts.data(), 1, static_cast<unsigned int>( i + 1 ), typeCaps ) !=
					BDPTUtilities::eTypeCapOK ) {
				continue;
			}
			const bool neeDropCamera = i >= 2 && BDPTUtilities::AnyNeedsTypeSplit(
				eyeVerts.data(), 1, static_cast<unsigned int>( i - 1 ), typeCaps );
			if( v.type != BDPTVertex::SURFACE && v.type != BDPTVertex::MEDIUM ) {
				continue;
			}
			if( v.type == BDPTVertex::SURFACE && !v.pMaterial ) {
				continue;
			}
			if( !v.isConnectible ) {
				continue;
			}

			const bool eyeIsMedium_vcm = ( v.type == BDPTVertex::MEDIUM );

			sampler.StartStream( 48 + static_cast<unsigned int>( i ) );

			Scalar seeThroughProb = 1;	// DL-424: 1 = an ordinary visible connection
			unsigned int seeThroughGaps = 0;	// DL-467: the gaps are light-walk surface hits
			typename Traits::value_type seeThroughTr = Traits::zero();
			if constexpr( Traits::is_pel ) {
				seeThroughTr = RISEPel( 1, 1, 1 );
			} else {
				seeThroughTr = 1;
			}

			LightSample ls;
			if( !pLS->SampleLight( scene, luminaries, sampler, ls ) ) {
				continue;
			}
			if( ls.pdfSelect <= 0 || ls.pdfPosition <= 0 ) {
				continue;
			}

			Vector3 dirToLight = Vector3Ops::mkVector3( ls.position, v.position );
			const Scalar dist = Vector3Ops::Magnitude( dirToLight );
			if( dist < VCM_RAY_EPSILON ) {
				continue;
			}
			dirToLight = dirToLight * ( Scalar( 1 ) / dist );
			const Scalar distSq = dist * dist;

			// Visibility: for env-light, infinite ray in actually-
			// sampled wi (= -ls.normal); for explicit lights, segment
			// to the light surface.  Synthesised far-distance target
			// reuses the existing IsVisible(p,q) overload.
			{
				Point3 visTargetVCM = ls.position;
				if( ls.pEnvLight ) {
					const Vector3 wiVis(
						-ls.normal.x, -ls.normal.y, -ls.normal.z );
					const Scalar kVisFar = Scalar( 1.0e6 );
					visTargetVCM = Point3(
						v.position.x + wiVis.x * kVisFar,
						v.position.y + wiVis.y * kVisFar,
						v.position.z + wiVis.z * kVisFar );
				}
				if( !VCMIsVisible( caster, v.position, visTargetVCM, sampler, (sceneAlpha ? &boundaryHits : nullptr) ) ) {
					// DL-424: a delta light behind thin-weave delta
					// pass-throughs only -- BDPT's DL-330/425 see-through
					// connection.  MIS-weighted below with the emission
					// density scaled by the gaps' pseudo-probability
					// product, ConvertLightSubpath's twin.
					const RayCaster* pRCst = dynamic_cast<const RayCaster*>( &caster );
					if( ls.pEnvLight || !ls.isDelta || !ls.pLight || !seeThroughLive || !pRCst ) {
						continue;
					}
					Scalar walkNM = 0;
					if constexpr( Traits::is_nm ) {
						walkNM = tag.nm;
					}
					RISEPel walkT( 1, 1, 1 );
					unsigned int kGaps = 0;
					Scalar walkProb = 1;
					if( pRCst->CastShadowRayAutoSampled( Ray( v.position, dirToLight ), dist - VCM_RAY_EPSILON,
							Traits::is_nm, walkNM, walkT, true, sampler, (sceneAlpha ? &boundaryHits : nullptr),
							dist, VCM_RAY_EPSILON, 0, 0, false, &kGaps, &walkProb ) || kGaps == 0 || !( walkProb > 0 ) ) {
						continue;
					}
					seeThroughProb = walkProb;
					seeThroughGaps = kGaps;
					if constexpr( Traits::is_pel ) {
						seeThroughTr = walkT;
					} else {
						seeThroughTr = walkT[0];
					}
				}
			}

			const BDPTVertex& prev = eyeVerts[i - 1];
			Vector3 woAtEye = Vector3Ops::mkVector3( prev.position, v.position );
			const Scalar woDist = Vector3Ops::Magnitude( woAtEye );
			if( woDist < VCM_RAY_EPSILON ) {
				continue;
			}
			woAtEye = woAtEye * ( Scalar( 1 ) / woDist );

			// Evaluate Le at the light toward the eye vertex.  ILight
			// (delta lights) use the Pel-only API with luminance
			// projection for the NM path; mesh luminaries route
			// through IEmitter which has a proper NM virtual.
			// For env-light, the actually-sampled sky direction wi is
			// stored as `-ls.normal` (SampleEnvLightEmission sets
			// `sample.normal = -wi`).  The disc-position-derived
			// dirToLight only approximates wi (off by the disc-offset
			// geometry) — using dirToLight for env lookup / BSDF /
			// pdf / visibility produces systematic wrong-color and
			// wrong-energy on non-uniform HDRIs (adversarial review
			// P1a, 2026-05-25).  Switch every env-evaluation to wi.
			const bool envCaseVCM = ( ls.pEnvLight != 0 );
			Vector3 wiForLight_vcm = dirToLight;
			if( envCaseVCM ) {
				wiForLight_vcm = Vector3(
					-ls.normal.x, -ls.normal.y, -ls.normal.z );
			}

			typename Traits::value_type Le = Traits::zero();
			if( ls.pLight ) {
				Le = EvalLightRadiance<Tag>( *ls.pLight, -dirToLight, tag );
			} else if( ls.pLuminary && ls.pLuminary->GetMaterial() ) {
				const IEmitter* pEmitter = ls.pLuminary->GetMaterial()->GetEmitter();
				if( pEmitter ) {
					RayIntersectionGeometric rig( Ray( ls.position, -dirToLight ), nullRasterizerState );
					// DL-298: the ONE shared emitter-record fill (world
					// position, normals, `onb`, UV, `Po`) -- the same function
					// `SampleLight`'s RGB record, both PT NEE arms, BDPT's NM
					// hero / HWSS rebuilds and the photon tracers use.  DL-44:
					// the UV is the sampled emitter UV; this function is
					// templated over `Tag`, so one call fixes both
					// `EvaluateNEE` (Pel) and `EvaluateNEENM`.  `Po` is
					// ungated and ray-free (`LightSampler::EmitterObjectPoint`).
					LightSampler::FillEmitterRecord( rig, ls.position, ls.normal, ls.ptCoord, ls.ptObjIntersec, ls.pLuminary, scene.GetCamera(), ls.bHasVertexColor, ls.vColor );
					// THE FOURTH `ApplyEmitterSurface` consumer of
					// `SampleLight`'s one probed payload (slice S3,
					// docs/SIGNALS_UNDER_BIDIRECTIONAL_TRANSPORT.md §5): VCM's
					// light-vertex NEE record.  A no-op when the probe was
					// gated off or refused.
					LightSampler::ApplyEmitterSurface( rig, ls.surface );
					// DL-320: `ls.normal` is the face `SampleLight` picked for
					// the light subpath's own continuation; this record looks
					// toward the eye vertex instead, which a double-sided
					// emitter lights from whichever face faces it.
					const Vector3 lsFace = EmitterSides::FaceToward(
						LightSampler::LuminaryIsTwoSided( ls.pLuminary ), ls.normal, -dirToLight );
					if( Vector3Ops::Dot( lsFace, ls.normal ) < 0 ) {
						rig.vNormal = lsFace;
						rig.vGeomNormal = lsFace;
						rig.onb.CreateFromW( lsFace );
					}
					Le = EvalEmitterRadiance<Tag>( *pEmitter, rig, -dirToLight, lsFace, tag );
				}
			} else if( envCaseVCM ) {
				// Env-light NEE: look up radiance at the actually-
				// sampled sky direction wi (not the disc-derived
				// approximation).  GetRadiance{,NM} ignores the origin.
				RasterizerState nullRast = {0};
				Ray skyProbe( v.position, wiForLight_vcm );
				Le = EvalEnvRadiance<Tag>( *ls.pEnvLight, skyProbe, nullRast, tag );
			}
			if( PositiveMagnitude( Le ) <= 0 ) {
				continue;
			}

			// BSDF eval in sampled wi (env) or dirToLight (explicit).
			const typename Traits::value_type fEye =
				RISE::PathValueOps::EvalAreaBSDFAtVertex<Tag>( v, wiForLight_vcm, woAtEye, tag );
			if( PositiveMagnitude( fEye ) <= 0 ) {
				continue;
			}

			// MIS bookkeeping direction: for env-light, use the SAMPLED
			// wi so wLight, wCamera, bsdf{Dir,Rev}PdfW, cos terms are
			// all consistent with the contribution direction.  Mixing
			// dirToLight here with wi above biases the SmallVCM weight
			// on non-uniform HDRIs (adversarial review round 2, P1).
			const Vector3 dirForMIS_vcm = wiForLight_vcm;

			const Scalar bsdfDirPdfW =
				RISE::PathValueOps::EvalPdfAtVertex<Tag>( v, woAtEye, dirForMIS_vcm, tag );
			const Scalar bsdfRevPdfW =
				RISE::PathValueOps::EvalPdfAtVertex<Tag>( v, dirForMIS_vcm, woAtEye, tag );

			// Geometry-term cosines use the GEOMETRIC normal — the
			// solid-angle <-> area Jacobian depends on actual face
			// orientation (Veach §8.2.2 / PBRT 4e §13.6.4).  On the light
			// side the only normal available is `ls.normal`, which
			// `IObject::UniformRandomPoint` supplies: on a mesh luminary
			// that is the INTERPOLATED VERTEX normal where the mesh has
			// per-vertex normals and the face normal where it does not
			// (`GeometricUtilities::PointOnTriangle` averages `t.normals[]`
			// and only cross-products as a fallback).  It is used as-is
			// because it is the sampler's own normal and therefore the one
			// `pdfPosition` was expressed against; on a smooth-shaded mesh
			// emitter it is a shading normal, and that inherited
			// approximation is pre-existing and out of this slice's scope
			// (an earlier comment here asserted it was geometric).
			// Medium vertices have no surface normal; eye-side cosine is omitted.
			const Scalar cosAtEye = eyeIsMedium_vcm
				? Scalar( 1.0 )
				: fabs( Vector3Ops::Dot( v.geomNormal, dirForMIS_vcm ) );
			Scalar cosAtLight = 0;
			Scalar G = 0;
			if( ls.isDelta ) {
				cosAtLight = 1;
				G = eyeIsMedium_vcm ? ( Scalar( 1.0 ) / distSq ) : ( cosAtEye / distSq );
			} else {
				cosAtLight = fabs( Vector3Ops::Dot( ls.normal, -dirForMIS_vcm ) );
				G = eyeIsMedium_vcm ? BDPTUtilities::GeometricTermSurfaceMedium( ls.position, ls.normal, v.position )
				                    : ( ( cosAtEye * cosAtLight ) / distSq );
			}
			if( ( !eyeIsMedium_vcm && cosAtEye <= 0 ) || G <= 0 ) {
				continue;
			}

			const Scalar directPdfW = ls.isDelta
				? Scalar( 1 )
				: envCaseVCM ? ls.pdfDirection : ( ls.pdfPosition * distSq / cosAtLight );

			Scalar emissionDirPdfSA = 0;
			if( ls.pLuminary ) {
				// DL-320: the two-faced density for a double-sided emitter,
				// the same function `SampleLight` draws from.
				emissionDirPdfSA = EmitterSides::CosineEmissionPdf(
					LightSampler::LuminaryIsTwoSided( ls.pLuminary ), ls.normal, -dirToLight );
			} else if( ls.pLight ) {
				// DL-424: through gaps, the light side reaches v only via
				// their draws (seeThroughProb == 1 otherwise).
				emissionDirPdfSA = ls.pLight->pdfDirection( -dirToLight ) * seeThroughProb;
			} else if( envCaseVCM ) {
				// Env emission: query at the actually-sampled wi to
				// match the wi used for Le and BSDF eval above.
				const EnvironmentSampler* pEnvSamp = pLS->GetEnvironmentSampler();
				if( pEnvSamp ) {
					emissionDirPdfSA = pEnvSamp->Pdf( wiForLight_vcm );
				}
			}
			const Scalar lightPickProb = ls.pdfSelect;

			// wLight = relative pdf of the "BSDF-sampling at the eye
			// vertex by chance lands on the light's NEE direction"
			// alternative.  For DELTA-POSITION lights (omni, spot,
			// directional) the BSDF can't sample to land on a delta
			// position by random scattering — the alternative has
			// zero density.  ls.directPdfW is set to 1 as a SmallVCM
			// placeholder for delta lights so the contribution
			// formulas don't divide by infinity, but treating that 1
			// as a real solid-angle pdf and feeding it into wLight
			// leaves the alternative with positive weight, which
			// dilutes NEE in the MIS sum and biases the rendered
			// image low (~27% on a delta-omni-lit Lambertian scene
			// under the balance heuristic).  Skip the alternative for
			// delta lights.
			//
			// This applies to wLight ONLY.  The symmetric-looking
			// conclusion for wCamera — "NEE is the only strategy that
			// can sample a path through a delta vertex" — is FALSE and
			// was an over-correction; see the wCamera block below.
			Scalar wLight = ls.isDelta
				? Scalar( 0 )
				: bsdfDirPdfW / ( lightPickProb * directPdfW );
			// DL-467: wLight's one term is the eye hitting the light (s =
			// 0) -- an eye-walk surface hit on an area light, an escape
			// for an environment -- which exists only within the eye
			// walk's caps.
			if( wLight > 0 ) {
				VCMWalkCount eyeHit = neeEyeCount[i];
				if( ls.pEnvLight ) eyeHit.escape = true;
				else eyeHit.surface++;
				if( !BDPTUtilities::EyeWalkCanGenerate( eyeHit.surface, eyeHit.volume, eyeHit.escape, depthCaps.eye ) ) {
					wLight = 0;
				}
			}

			// wCamera = relative pdf of the strategies that reach this
			// same path from the LIGHT side: the t=1 light-tracing
			// splat, the s>=2 interior connections, and (when VM is
			// on) vertex merging.  Unlike wLight, these do NOT have to
			// "land on" the light vertex by chance — they START there
			// and sample an EMISSION DIRECTION, which has a perfectly
			// ordinary solid-angle density even when the light's
			// POSITION is a Dirac delta.  So wCamera must be computed
			// for delta-position lights too (2026-09-04).  Gating it
			// on `!ls.isDelta` (as this site used to) left NEE at
			// weight 1 while `SplatLightSubpathToCameraImpl` still
			// contributed its own 1/(1+wLight) share of the SAME
			// path — a partition-of-unity violation whose size is
			// exactly the splat's share of the two-strategy split, so
			// it is geometry-dependent and cannot be bounded by a
			// constant: measured +2.96 % on a 2.8-unit quad 3 units
			// from an omni light, +0.8 % on VCMStrategyBalanceTest's
			// topology A, 0 % on any area light.  See
			// docs/CLOTH_FABRIC_DESIGN.md §15 debt 24.
			//
			// camFactor is the AREA-measure density of generating this
			// eye vertex by sampling an emission direction at the
			// light, i.e. p_emit_dir->A(x) = pdfDir * cos_x / dist^2.
			// It is written in that form deliberately: the SmallVCM
			// spelling `(emissionPdfW_geom * cosAtEye) / (directPdfW *
			// cosAtLight)` is ALGEBRAICALLY THE SAME NUMBER whenever
			// directPdfW is the honest area->solid-angle conversion
			// `pdfPosition * dist^2 / cosAtLight` (the pdfPosition and
			// cosAtLight factors cancel), but it divides by two
			// quantities that are placeholders for a delta light
			// (directPdfW := 1, cosAtLight := 1) and so silently
			// produces the wrong value there.  The p_emit_dir->A form
			// never touches either, needs no isDelta branch, and is
			// the quantity the balance heuristic actually calls for:
			// with dVCM_eye = N / p_cam->A(x), `camFactor * dVCM_eye`
			// is exactly the reciprocal of the splat's own
			// `wLight = (p_cam->A / N) * (vmFactor + dVCM_light)`, so
			// NEE + splat (+ merge) sum to 1 by construction.
			//
			// Lights with no emission-direction sampling at all
			// (DirectionalLight, AmbientLight — both return
			// pdfDirection() == 0, and VCM never emits photons from
			// them) fall out with camFactor = 0, hence wCamera = 0 and
			// NEE at full weight, which is correct: there is no
			// competing light-side strategy to share with.  Note the
			// arithmetic is vacuous today -- VCM does not sample
			// directional or ambient lights AT ALL (a directional-lit
			// Lambertian quad renders 0 under VCM where PT and BDPT
			// agree; docs/SUBMERGED_CAMERA_IOR_SEEDING.md records the
			// gap) -- so this branch documents the weight the path
			// WILL take once that sampling exists, not a path that
			// renders now.
			Scalar wCamera = 0;
			// DL-467: the light walk behind the light-side strategies
			// starts at the root (plus the gaps of a see-through).
			VCMWalkCount neeLightBase;
			neeLightBase.surface = seeThroughGaps;
			const VCMWindowed neeEyeWin = EyeSideWindow( eyeVerts, eyeMis, i, neeLightBase, false, depthCaps,
				EyeHandedCount( neeEyeCount, i, false ) );
			if( emissionDirPdfSA > 0 && distSq > 0 && !neeEyeWin.none ) {
				const Scalar camFactor =
					( (envCaseVCM ? ls.pdfPosition : emissionDirPdfSA / distSq) * ( eyeIsMedium_vcm ? v.sigma_t_scalar : cosAtEye ) );
				wCamera = camFactor * (
					VertexMergeFactorVC( VCMIntegrator::BoundaryVolumeNormalization(norm, v), eyeIsMedium_vcm )	// DL-469
					+ neeEyeWin.mis.dVCM
					+ neeEyeWin.mis.dVC * bsdfRevPdfW );
			}
			if( neeDropCamera ) {
				wCamera = 0;
			}
			const Scalar weight = Scalar( 1 ) / ( VCMMis( wLight ) + VCMMis( Scalar( 1 ) ) + VCMMis( wCamera ) );

			Scalar invLightPdfArea = ls.pdfSelect * ls.pdfPosition;
			if( invLightPdfArea <= 0 ) {
				continue;
			}

			// Env-light: bypass disc-based G/invLightPdfArea, use the
			// standard PT env-NEE formula at the SAMPLED wi.  Keeps
			// the SmallVCM (wLight + 1 + wCamera) MIS weight since
			// substituting a PT-style power-2 here breaks the
			// composition with the s>=2 / VM strategies that still
			// use the SmallVCM weight family (tested broken on
			// spectral BDPT: dropped to 31% of PT).
			//
			// Media-aware connection transmittance — Pre-Phase-1
			// Piece 2 (2026-05-31): VCM connection strategies now
			// mirror BDPT's `EvalConnectionTransmittance` boundary
			// walk.  Pre-fix VCM was binary-shadow only (Tr=1) and
			// over-counted on any participating-medium scene.
			// Env-NEE evaluates Tr along the SAMPLED wi to
			// RISE_INFINITY via the Ray+maxDist overload, matching
			// BDPT's round-5 P2 fix and PT's env-NEE convention.
			// Explicit-light NEE uses the Point3+Point3 overload.
			// Medium-bookkeeping (pMediumObject, pMediumVol) comes
			// from the eye vertex `v` — the connection ray starts
			// inside `v`'s medium.  Tr does NOT enter the SmallVCM
			// dVCM/dVC/dVM recurrence (Georgiev 2012 Appendix A):
			// the running quantities are pdf-bookkeeping and Tr
			// cancels in pdf ratios.
			if( envCaseVCM ) {
				const EnvironmentSampler* pEnvSamp = pLS->GetEnvironmentSampler();
				if( !pEnvSamp ) continue;
				const Scalar pdfSA = pEnvSamp->Pdf( wiForLight_vcm );
				if( pdfSA <= 0 ) continue;
				const Scalar cosEyeWi = eyeIsMedium_vcm
					? Scalar( 1.0 )
					: fabs( Vector3Ops::Dot( v.geomNormal, wiForLight_vcm ) );
				// Continuous-PMF env-NEE rescale — see BDPT twin
				// (BDPTIntegrator.cpp ~line 3965) for the full
				// rationale.  ls.pdfSelect equals
				// `LightSampler::EnvSelectProbability()` for env
				// samples (set by `SampleLight` after
				// `SampleEnvLightEmission` returns); the prior
				// formula assumed pdfSelect = 1 (env-only) and
				// under-credited env-NEE in mixed env+other-light
				// scenes by a factor of `cachedEnvSelectProb`.
				const Scalar invLightSelect = ( ls.pdfSelect > 0 ) ?
					( Scalar( 1 ) / ls.pdfSelect ) : Scalar( 0 );
				Ray envRayVCM( v.position, wiForLight_vcm );
				const typename Traits::value_type Tr_conn_env =
					EvalConnectionTrRay<Tag>(
						bdpt, envRayVCM, RISE_INFINITY,
						scene, caster,
						v.pMediumObject, v.pMediumVol, tag, (sceneAlpha ? &boundaryHits : nullptr) );
				const typename Traits::value_type contribution =
					VertexThroughput<Tag>( v, tag ) * fEye * Le * Tr_conn_env *
					( cosEyeWi / pdfSA ) * weight * invLightSelect;
				total = total + contribution;
				continue;
			}

			const typename Traits::value_type Tr_conn_nee =
				EvalConnectionTr<Tag>(
					bdpt, v.position, ls.position,
					scene, caster,
					v.pMediumObject, v.pMediumVol, tag, (sceneAlpha ? &boundaryHits : nullptr) );
			// DL-09: the NEE connection segment's graded-index factor
			// (n_eye/n_light)^2 when both ends lie in one graded medium
			// (docs/DEBT_LEDGER.md §3(ii)); exactly 1
			// otherwise.  Throughput only -- no pdf above reads it.
			const Scalar gradedScale = GradedIndexMedium::ConnectionScaleToPoint(
				v.pGradedMedium, v.gradedIOR, ls.position );
			const typename Traits::value_type contribution =
				VertexThroughput<Tag>( v, tag ) * fEye * Le * Tr_conn_nee * seeThroughTr * ( G / invLightPdfArea ) * ( weight * gradedScale );
			total = total + contribution;
		}

		return total;
	}
}

RISEPel VCMIntegrator::EvaluateNEE(
	const IScene& scene,
	const IRayCaster& caster,
	ISampler& sampler,
	const std::vector<BDPTVertex>& eyeVerts,
	const std::vector<VCMMisQuantities>& eyeMis,
	const VCMNormalization& norm
	) const
{
	return EvaluateNEEImpl<PelTag>(
		scene, caster, *pGenerator, sampler, eyeVerts, eyeMis, norm, PelTag{} );
}

//////////////////////////////////////////////////////////////////////
// SplatLightSubpathToCamera — per-vertex t=1 strategy
//
// For each non-delta light-subpath vertex (surface OR the light
// itself), projects onto the camera sensor, shadow-tests the
// connection, evaluates the BSDF/emitter toward the camera, and
// splats the MIS-weighted contribution to the splat film.
//
// SmallVCM weight formula for t=1:
//   wLight  = (cameraPdfA / mLightSubPathCount)
//           * (mMisVmWeightFactor
//              + L.dVCM
//              + L.dVC * bsdfRevPdfW)
//   w       = 1 / (wLight + 1)
//
// where:
//   cameraPdfA   = solid-angle camera pdf * cosAtLight / dist^2
//                  (area measure at the light vertex)
//   bsdfRevPdfW  = BSDF pdf at the light vertex for the reverse
//                  direction (from light to previous light vertex),
//                  zero for the light endpoint itself (s=1)
//
// For s=1 (the LIGHT-type vertex splatting to camera) we skip the
// BSDF evaluation and use the emitter radiance directly.  The
// contribution then divides by pdfLight = v[0].pdfFwd in area
// measure.
//////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////
// SplatLightSubpathToCameraImpl — templated body shared by Pel and NM
// variants.  ToSplatRGB<Tag> converts the per-wavelength scalar
// contribution to XYZ tri-stimulus in the NM path; Pel is a no-op.
//////////////////////////////////////////////////////////////////////
namespace
{
	template<class Tag>
	void SplatLightSubpathToCameraImpl(
		const std::vector<BDPTVertex>& lightVerts,
		const std::vector<VCMMisQuantities>& lightMis,
		const IScene& scene,
		const IRayCaster& caster,
		const BDPTIntegrator& bdpt,
		const ICamera& camera,
		const Point2& cameraLensSample,
		const unsigned int filmWidth,
		const unsigned int filmHeight,
		SplatFilm& splatFilm,
		const VCMNormalization& norm,
		const IPixelFilter* pixelFilter,
		const Scalar splatScale,
		const Tag& tag, ISampler& sampler
		)
	{
        MediumBoundaryHits boundaryHits;
    const bool sceneAlpha = caster.GetLightSampler() && caster.GetLightSampler()->SceneHasAlphaCoverage();
		using Traits = SpectralValueTraits<Tag>;

		if( lightVerts.size() != lightMis.size() || lightVerts.empty() ) {
			return;
		}
		if( norm.mLightSubPathCount <= 0 ) {
			return;
		}

		// Delta-DIRECTION camera (orthographic): the light-tracing
		// strategy cannot scatter a non-specular light vertex into the
		// camera's single parallel direction -- that density is zero --
		// so the whole splat pass is skipped, exactly as
		// `BDPTIntegrator`'s t==1 branch has always done.  Without this
		// the splat both misdirects energy (`Rasterize` on an ortho
		// camera answers for a DIFFERENT camera vertex than the one the
		// eye subpath used, since every pixel has its own ray origin)
		// and takes MIS mass that `wLight` never reserves for it.
		if( BDPTCameraUtilities::IsDeltaDirection( camera ) ) {
			return;
		}

		// Debt 28 -- FINITE-APERTURE cameras.  The camera end of every
		// t=1 splat on this subpath is a point drawn from the entrance
		// APERTURE with the primary rays' own shape and density, not
		// the lens centre.  For a pinhole / fisheye it IS the lens
		// centre and nothing below changes; for a thin lens it is a
		// sampled lens point, which is what gives the splat layer the
		// same depth of field the eye layer has.  `Importance` folds in
		// 1 / (its area density) and the aperture cosine, so the
		// contribution needs no extra factor; `cameraPdfA` below is
		// unchanged because the aperture-positional density is common
		// to every strategy and cancels out of the SmallVCM weight
		// ratio (see CameraUtilities.h).
		//
		// ONE sample for the whole subpath, not one per vertex: the
		// splats from a single light subpath are already correlated
		// through their shared vertices, there are W*H subpaths per
		// iteration so the aperture is densely covered across the
		// film, and re-drawing per vertex would need a sampler this
		// function does not take.
		const BDPTCameraUtilities::ApertureSample apertureSample =
			BDPTCameraUtilities::SampleAperture( camera, cameraLensSample );
		const Point3 camPos = apertureSample.point;

		// DL-317 / DL-380: the by-path subsurface partition, per vertex.
		static thread_local BDPTUtilities::LightJumpPartition partition;
		partition.Build( lightVerts, MergingActive( norm ), VCMIntegrator::SeeThroughLive( caster ) );	// DL-424: the see-through NEE is an eye-family witness
		const BDPTUtilities::EyeWalkCaps eyeCaps = VCMEyeWalkCaps( bdpt );
		const VCMDepthCaps depthCaps = MakeVCMDepthCaps( bdpt );	// DL-467
		const BDPTUtilities::BounceTypeCaps typeCaps = VCMBounceTypeCaps( bdpt );	// DL-471
		for( std::size_t i = 0; i < lightVerts.size(); i++ )
		{
			// DL-471: t = 1, light endpoint lightVerts[i]; a path with an
			// undeclared-type vertex at a counted position is S0 / NEE's.
			// DL-481: a counted endpoint with a split is priced by its
			// allowed lobe types (splatPlan, applied below).
			BDPTUtilities::TypeCapPlan splatPlan;
			if( typeCaps.active && ( !BDPTUtilities::TypeCapAdmits( BDPTUtilities::JoinedTypeCapPlan(
					lightVerts.data(), nullptr, static_cast<unsigned int>( i + 1 ), 1, typeCaps, splatPlan ) ) ||
				( i >= 2 && BDPTUtilities::AnyNeedsTypeSplit( lightVerts.data(), 2, static_cast<unsigned int>( i ), typeCaps ) ) ) ) {
				continue;
			}
			const BDPTVertex& v = lightVerts[i];
			if( v.contactCovered ) {
				continue;	// DL-408: a contact-covered SSS exit's connections are occluded (BDPTVertex::contactCovered).
			}

			if( v.volumeBounces > bdpt.GetStabilityConfig().maxVolumeBounce ) {
				continue;
			}
			// The camera vertex counts no surface hit (eye part S = 0).
			if( !partition.Keeps( i, 0u, v.volumeBounces, eyeCaps ) ) {
				continue;
			}

			if( !v.isConnectible ) {
				continue;
			}
			// SmallVCM: the LIGHT endpoint (i=0) is not splatted to the
			// camera.  Its sole possible contribution — "primary ray hits
			// emitter" — is already accounted for by EvaluateS0 with
			// full weight (see the i==1 gate in EvaluateS0Impl).
			// Splatting it here too would be pure double counting, and
			// MIS can't rescue that because with VM enabled the wLight
			// formula includes mMisVmWeightFactor which has no mirror
			// term in wCamera at eyeMis[1] (dVC=0 there), producing an
			// asymmetric weight split that dims the emitter.
			if( i == 0 || v.type == BDPTVertex::LIGHT ) {
				continue;
			}
			if( v.type != BDPTVertex::SURFACE && v.type != BDPTVertex::MEDIUM ) {
				continue;
			}
			const bool lightIsMedium_t1 = ( v.type == BDPTVertex::MEDIUM );

			Point2 rasterPos;
			if( !BDPTCameraUtilities::RasterizeThrough(
					camera, v.position, apertureSample, rasterPos ) ) {
				continue;
			}
			if( !BDPTCameraUtilities::IsPointPastNearClip( camera, v.position ) ) {
				continue;
			}

			Vector3 dirToCam = Vector3Ops::mkVector3( camPos, v.position );
			const Scalar dist = Vector3Ops::Magnitude( dirToCam );
			if( dist < VCM_RAY_EPSILON ) {
				continue;
			}
			dirToCam = dirToCam * ( Scalar( 1 ) / dist );
			const Scalar tNear = BDPTCameraUtilities::ComputeNearClipDistance( camera, -dirToCam );
			if( tNear >= dist - VCM_RAY_EPSILON ) {
				continue;
			}
			const Point3 camVisEnd = ( tNear > Scalar( 0 ) )
				? Point3Ops::mkPoint3( camPos, ( -dirToCam ) * tNear )
				: camPos;

			if( !VCMIsVisible( caster, v.position, camVisEnd, sampler, (sceneAlpha ? &boundaryHits : nullptr) ) ) {
				continue;
			}
			const Scalar distSq = dist * dist;

			Ray camRay( camPos, -dirToCam );
			const Scalar We = BDPTCameraUtilities::Importance( camera, camRay );
			if( We <= 0 ) {
				continue;
			}

			// Light-tracing connection cosine: GEOMETRIC normal at the
			// light-vertex hit; this is the area-element Jacobian for
			// the camera connection (Veach §8.2.2).
			// Medium vertices have no surface normal; omit cosine (use 1.0).
			const Scalar cosAtLight = lightIsMedium_t1
				? Scalar( 1.0 )
				: fabs( Vector3Ops::Dot( v.geomNormal, dirToCam ) );
			if( !lightIsMedium_t1 && cosAtLight <= 0 ) {
				continue;
			}
			const Scalar G = cosAtLight / distSq;

			const Scalar camPdfDirSA = BDPTCameraUtilities::PdfDirection( camera, camRay );
			if( camPdfDirSA <= 0 ) {
				continue;
			}
			const Scalar cameraPdfA = lightIsMedium_t1
				? BDPTUtilities::SolidAngleToAreaMedium( camPdfDirSA, v.sigma_t_scalar, distSq )
				: ( camPdfDirSA * cosAtLight / distSq );

			typename Traits::value_type contribution = Traits::zero();
			Scalar bsdfRevPdfW = 0;

			if( v.type == BDPTVertex::LIGHT )
			{
				typename Traits::value_type Le = Traits::zero();
				if( v.pLight ) {
					Le = EvalLightRadiance<Tag>( *v.pLight, dirToCam, tag );
				} else if( v.pLuminary && v.pLuminary->GetMaterial() ) {
					const IEmitter* pEmitter = v.pLuminary->GetMaterial()->GetEmitter();
					if( pEmitter ) {
						RayIntersectionGeometric rig(
							Ray( v.position, dirToCam ), nullRasterizerState );
						PathVertexEval::PopulateRIGFromVertex( v, rig );
						Le = EvalEmitterRadiance<Tag>( *pEmitter, rig, dirToCam, v.geomNormal, tag );
					}
				}
				if( PositiveMagnitude( Le ) <= 0 ) {
					continue;
				}

				const Scalar pdfLightArea = v.pdfFwd;
				if( pdfLightArea <= 0 ) {
					continue;
				}
				contribution = Le * ( G * We / pdfLightArea );
				bsdfRevPdfW = 0;
			}
			else
			{
				if( v.type == BDPTVertex::SURFACE && !v.pMaterial ) {
					continue;
				}
				if( i < 1 ) {
					continue;
				}
				const BDPTVertex& prev = lightVerts[i - 1];
				Vector3 wiAtLight = Vector3Ops::mkVector3( prev.position, v.position );
				const Scalar wiDist = Vector3Ops::Magnitude( wiAtLight );
				if( wiDist < VCM_RAY_EPSILON ) {
					continue;
				}
				wiAtLight = wiAtLight * ( Scalar( 1 ) / wiDist );

				// DL-317: a kept light-side entry re-emits with Sw in the
				// direction it LEAVES toward the camera; the arrival
				// "direction" from the hit where the light went in is the
				// jump, not a ray, so it must not be the Sw argument.
				// DL-14 / DL-402: shade with the footprint of the pixel this
				// splat lands in (PathVertexEval::StampPixelFootprint).
				BDPTVertex footprinted;
				const BDPTVertex& shadeV = RISE::PathVertexEval::WithPixelFootprint( camera, apertureSample, v, footprinted );
				typename Traits::value_type fLight =
					RISE::PathValueOps::EvalLightEndAreaBSDFAtVertex<Tag>( shadeV, wiAtLight, dirToCam, tag );
				if( PositiveMagnitude( fLight ) <= 0 ) {
					continue;
				}
				// DL-481: only the lobe types the per-type caps allow.
				if( splatPlan.splitLight ) {
					typename Traits::value_type fl[5];
					if( !RISE::PathValueOps::EvalAreaBSDFByTypeAtVertex<Tag>( shadeV, wiAtLight, dirToCam, tag, fl ) ) {
						continue;
					}
					fLight = BDPTUtilities::AllowedTypeProduct<typename Traits::value_type>( splatPlan, typeCaps, fl, fl );
					if( PositiveMagnitude( fLight ) <= 0 ) {
						continue;
					}
				}

				bsdfRevPdfW =
					RISE::PathValueOps::EvalPdfAtVertex<Tag>( v, dirToCam, wiAtLight, tag );

				contribution = VertexThroughput<Tag>( v, tag ) * fLight * ( G * We );
			}

			// DL-09: the splat segment's graded-index factor
			// (n_camera/n_light)^2 when camera and light vertex lie in one
			// graded medium (a camera seeded inside it); exactly 1 otherwise.
			{
				const Scalar gradedScale = GradedIndexMedium::ConnectionScaleFromPoint(
					camPos, v.pGradedMedium, v.gradedIOR );
				if( gradedScale != Scalar( 1 ) ) {
					contribution = contribution * gradedScale;
				}
			}

			// DL-317: at a kept light-side entry the eye family has no
			// strategy (nothing connects or merges across the jump, and
			// entries are never stored for merging), so wLight is 0.
			// DL-467: the eye-side strategies need an eye walk from the
			// bare camera to cover lightVerts[i], [i-1], ...
			const VCMWindowed splatWin = LightSideWindow( lightVerts, lightMis, i, VCMWalkCount(), false, depthCaps,
				LightHandedCount( lightVerts, LightPrefixCount( lightVerts, i ), i, false ) );
			const Scalar wLight = ( v.isBSSRDFEntry || splatWin.none ) ? Scalar( 0 ) :
				( cameraPdfA / norm.mLightSubPathCount ) *
				( VertexMergeFactorVC( VCMIntegrator::BoundaryVolumeNormalization(norm, v), lightIsMedium_t1 )	// DL-469
				  + splatWin.mis.dVCM + splatWin.mis.dVC * bsdfRevPdfW );
			const Scalar weight = Scalar( 1 ) / ( VCMMis( wLight ) + VCMMis( Scalar( 1 ) ) );

			// Media-aware connection transmittance — Pre-Phase-1
			// Piece 2 (2026-05-31).  Mirrors BDPT's t=1 splat site
			// at BDPTIntegrator.cpp ~line 4266: medium-bookkeeping
			// comes from the light vertex `v` because the connection
			// ray starts there and traverses outward to the camera.
			const typename Traits::value_type Tr_conn_splat =
				EvalConnectionTr<Tag>(
					bdpt, v.position, camVisEnd,
					scene, caster,
					v.pMediumObject, v.pMediumVol, tag, (sceneAlpha ? &boundaryHits : nullptr) );

			const typename Traits::value_type weighted = contribution * Tr_conn_splat * weight;

			// Defensive zero-skip: pre-refactor NM path dropped
			// non-positive contributions before the XYZ conversion.
			// Contributions are non-negative in practice (product of
			// throughput, BSDF, G, We, all >= 0), but preserving the
			// skip avoids splatting zeros to the film.
			if( PositiveMagnitude( weighted ) <= 0 ) {
				continue;
			}

			// Convert weighted contribution to RGB for splat write.
			// Pel passes through; NM applies ColorUtils::XYZFromNM.
			const std::pair<bool, RISEPel> rgb = ToSplatRGB<Tag>( weighted, tag );
			if( !rgb.first ) {
				continue;
			}

			const Scalar fx = rasterPos.x;
			const Scalar fy = static_cast<Scalar>( filmHeight ) - rasterPos.y;

			// DL-201: `splatScale` renormalizes an HWSS bundle whose
			// companion wavelengths were terminated, so the deposit
			// matches the lanes that actually ran rather than the N the
			// splat film's global denominator assumes.  Exactly 1.0 on
			// the Pel path and on any bundle that terminated nothing.
			const RISEPel deposit = rgb.second * splatScale;

			if( pixelFilter ) {
				splatFilm.SplatFiltered( fx, fy, deposit, *pixelFilter );
			} else {
				unsigned int sx = 0, sy = 0;
				if( !SplatFilm::NearestPixel( fx, fy, filmWidth, filmHeight, sx, sy ) ) continue;
				splatFilm.Splat( sx, sy, deposit );
			}
		}
	}
}

void VCMIntegrator::SplatLightSubpathToCamera(
	const std::vector<BDPTVertex>& lightVerts,
	const std::vector<VCMMisQuantities>& lightMis,
	const IScene& scene,
	const IRayCaster& caster,
	const ICamera& camera,
	const Point2& cameraLensSample,
	SplatFilm& splatFilm,
	const VCMNormalization& norm,
	const IPixelFilter* pixelFilter, ISampler* alphaSampler
	) const
{
    FallbackSampler alphaFallback( alphaSampler );
    ISampler& sampler = alphaFallback.Get();
	const IFilm* pFilm = scene.GetFilm();
	SplatLightSubpathToCameraImpl<PelTag>(
		lightVerts, lightMis, scene, caster, *pGenerator, camera, cameraLensSample,
		pFilm->GetWidth(), pFilm->GetHeight(),
		splatFilm, norm, pixelFilter, 1.0, PelTag{}, sampler );
}

//////////////////////////////////////////////////////////////////////
// EvaluateInteriorConnections — strategy (s>=2, t>=2)
//
// For every pair of non-delta SURFACE vertices on the light and eye
// subpaths, attempt an explicit connection and accumulate the
// MIS-weighted contribution.  SmallVCM interior weight (both sides
// are balanced factors of dVCM/dVC plus the mMisVmWeightFactor term
// that accounts for merging at either endpoint):
//
//   wLight  = cameraBsdfDirPdfA
//           * (mMisVmWeightFactor
//              + L.dVCM
//              + L.dVC * lightBsdfRevPdfW)
//   wCamera = lightBsdfDirPdfA
//           * (mMisVmWeightFactor
//              + C.dVCM
//              + C.dVC * cameraBsdfRevPdfW)
//   w       = 1 / (wLight + 1 + wCamera)
//
// where:
//   cameraBsdfDirPdfA = area-measure pdf of sampling the light
//                        vertex from the eye vertex via the eye's
//                        BSDF (at the eye vertex)
//   lightBsdfDirPdfA  = same, but at the light vertex sampling the
//                        eye vertex
//
// The contribution uses BDPT's formula:
//   contrib = lightEnd.throughput * fLight * G * fEye * eyeEnd.throughput * w
//
// Interior connections never produce splats; they always land in
// the current pixel's sampleColor.
//////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////
// EvaluateInteriorConnectionsImpl — templated body shared by the Pel
// and NM variants.  See EvaluateInteriorConnections above for the
// algorithm.  Pel/NM dispatch resolves BSDF evaluations at the light
// and eye endpoints plus throughput-field selection.
//////////////////////////////////////////////////////////////////////
namespace
{
	template<class Tag>
	typename SpectralValueTraits<Tag>::value_type EvaluateInteriorConnectionsImpl(
		const IScene& scene,
		const IRayCaster& caster,
		const BDPTIntegrator& bdpt,
		const std::vector<BDPTVertex>& lightVerts,
		const std::vector<VCMMisQuantities>& lightMis,
		const std::vector<BDPTVertex>& eyeVerts,
		const std::vector<VCMMisQuantities>& eyeMis,
		const VCMNormalization& norm,
		const Tag& tag, ISampler& sampler
		)
	{
        MediumBoundaryHits boundaryHits;
    const bool sceneAlpha = caster.GetLightSampler() && caster.GetLightSampler()->SceneHasAlphaCoverage();
		using Traits = SpectralValueTraits<Tag>;
		typename Traits::value_type total = Traits::zero();

		if( lightVerts.size() != lightMis.size() || eyeVerts.size() != eyeMis.size() ) {
			return total;
		}

		// DL-317 / DL-380: the by-path subsurface partition, per strategy.
		static thread_local BDPTUtilities::LightJumpPartition partition;
		partition.Build( lightVerts, MergingActive( norm ), VCMIntegrator::SeeThroughLive( caster ) );	// DL-424: the see-through NEE is an eye-family witness
		const BDPTUtilities::EyeWalkCaps eyeCaps = VCMEyeWalkCaps( bdpt );
		static thread_local std::vector<unsigned int> eyeSurface;	// eye-walk surface count of eyeVerts[0..j]
		eyeSurface.assign( eyeVerts.size(), 0u );
		for( std::size_t j = 1; j < eyeVerts.size(); j++ ) {
			eyeSurface[j] = eyeSurface[j - 1] + ( BDPTUtilities::CountsAsSurfaceHit( eyeVerts[j] ) ? 1u : 0u );
		}
		const VCMDepthCaps depthCaps = MakeVCMDepthCaps( bdpt );	// DL-467
		static thread_local std::vector<VCMWalkCount> eyeCount;	// eye-walk counts of eyeVerts[1..j]
		EyePrefixCounts( eyeVerts, eyeCount );
		const BDPTUtilities::BounceTypeCaps typeCaps = VCMBounceTypeCaps( bdpt );	// DL-471
		for( std::size_t i = 1; i < lightVerts.size(); i++ )
		{
			const BDPTVertex& lv = lightVerts[i];
			if( lv.contactCovered ) {
				continue;	// DL-408: a contact-covered SSS exit's connections are occluded (BDPTVertex::contactCovered).
			}
			const VCMWalkCount lightCount = LightPrefixCount( lightVerts, i );	// DL-467
			const VCMWalkCount lightHanded = LightHandedCount( lightVerts, lightCount, i, false );
			if( lv.type != BDPTVertex::SURFACE && lv.type != BDPTVertex::MEDIUM ) {
				continue;
			}
			if( lv.type == BDPTVertex::SURFACE && !lv.pMaterial ) {
				continue;
			}
			if( !lv.isConnectible ) {
				continue;
			}
			const bool lightIsMedium = ( lv.type == BDPTVertex::MEDIUM );

			const BDPTVertex& lvPrev = lightVerts[i - 1];
			Vector3 wiAtLight = Vector3Ops::mkVector3( lvPrev.position, lv.position );
			const Scalar wiLightDist = Vector3Ops::Magnitude( wiAtLight );
			if( wiLightDist < VCM_RAY_EPSILON ) {
				continue;
			}
			wiAtLight = wiAtLight * ( Scalar( 1 ) / wiLightDist );

			for( std::size_t j = 1; j < eyeVerts.size(); j++ )
			{
				const BDPTVertex& ev = eyeVerts[j];
				if( ev.contactCovered ) {
					continue;	// DL-408: a contact-covered SSS exit's connections are occluded (BDPTVertex::contactCovered).
				}
				if( ev.type != BDPTVertex::SURFACE && ev.type != BDPTVertex::MEDIUM ) {
					continue;
				}
				if( ev.type == BDPTVertex::SURFACE && !ev.pMaterial ) {
					continue;
				}
				if( !ev.isConnectible ) {
					continue;
				}

				if( lv.volumeBounces + ev.volumeBounces > bdpt.GetStabilityConfig().maxVolumeBounce ) {
					continue;
				}
				if( !partition.Keeps( i, eyeSurface[j], lv.volumeBounces + ev.volumeBounces, eyeCaps ) ) {
					continue;
				}
				// DL-471: per-path per-type caps of strategy (i+1, j+1); a
				// path with an undeclared-type vertex at a counted position is
				// S0 / NEE's.
				BDPTUtilities::TypeCapPlan connPlan;	// DL-481: split endpoints, applied below
				if( typeCaps.active && ( !BDPTUtilities::TypeCapAdmits( BDPTUtilities::JoinedTypeCapPlan(
						lightVerts.data(), eyeVerts.data(), static_cast<unsigned int>( i + 1 ),
						static_cast<unsigned int>( j + 1 ), typeCaps, connPlan ) ) ||
					( i >= 2 && BDPTUtilities::AnyNeedsTypeSplit( lightVerts.data(), 2, static_cast<unsigned int>( i ), typeCaps ) ) ||
					BDPTUtilities::AnyNeedsTypeSplit( eyeVerts.data(), 1, static_cast<unsigned int>( j ), typeCaps ) ) ) {
					continue;
				}
				const bool eyeIsMedium = ( ev.type == BDPTVertex::MEDIUM );

				const BDPTVertex& evPrev = eyeVerts[j - 1];
				Vector3 woAtEye = Vector3Ops::mkVector3( evPrev.position, ev.position );
				const Scalar woEyeDist = Vector3Ops::Magnitude( woAtEye );
				if( woEyeDist < VCM_RAY_EPSILON ) {
					continue;
				}
				woAtEye = woAtEye * ( Scalar( 1 ) / woEyeDist );

				Vector3 lightToEye = Vector3Ops::mkVector3( ev.position, lv.position );
				const Scalar dist = Vector3Ops::Magnitude( lightToEye );
				if( dist < VCM_RAY_EPSILON ) {
					continue;
				}
				lightToEye = lightToEye * ( Scalar( 1 ) / dist );
				const Scalar distSq = dist * dist;

				if( !VCMIsVisible( caster, lv.position, ev.position, sampler, (sceneAlpha ? &boundaryHits : nullptr) ) ) {
					continue;
				}

				// DL-317: Sw at a kept light-side entry is evaluated in the
				// direction it leaves toward the eye (see the splat twin).
				typename Traits::value_type fLight =
					RISE::PathValueOps::EvalLightEndAreaBSDFAtVertex<Tag>( lv, wiAtLight, lightToEye, tag );
				if( PositiveMagnitude( fLight ) <= 0 ) {
					continue;
				}
				typename Traits::value_type fEye =
					RISE::PathValueOps::EvalAreaBSDFAtVertex<Tag>( ev, -lightToEye, woAtEye, tag );
				if( PositiveMagnitude( fEye ) <= 0 ) {
					continue;
				}
				// DL-481: only the lobe types the per-type caps allow at a
				// split endpoint.
				if( connPlan.splitLight || connPlan.splitEye ) {
					typedef typename Traits::value_type VV;
					VV fl[5], fe[5];
					if( connPlan.splitLight &&
						!RISE::PathValueOps::EvalAreaBSDFByTypeAtVertex<Tag>( lv, wiAtLight, lightToEye, tag, fl ) ) {
						continue;
					}
					if( connPlan.splitEye &&
						!RISE::PathValueOps::EvalAreaBSDFByTypeAtVertex<Tag>( ev, -lightToEye, woAtEye, tag, fe ) ) {
						continue;
					}
					const VV P = BDPTUtilities::AllowedTypeProduct<VV>( connPlan, typeCaps, fl, fe );
					if( PositiveMagnitude( P ) <= 0 ) {
						continue;
					}
					if( connPlan.splitLight ) {
						fLight = P;
						if( connPlan.splitEye ) {
							fEye = VV( 1 );
						}
					} else {
						fEye = P;
					}
				}

				// Merge geometry term: GEOMETRIC normals on both sides
				// (the area-pdf <-> solid-angle Jacobian uses the actual
				// surface element, not the BSDF-frame shading normal).
				// Medium vertices have no surface normal; omit cosine (use 1.0).
				const Scalar cosAtLight = lightIsMedium ? Scalar( 1.0 ) : fabs( Vector3Ops::Dot( lv.geomNormal, lightToEye ) );
				const Scalar cosAtEye   = eyeIsMedium   ? Scalar( 1.0 ) : fabs( Vector3Ops::Dot( ev.geomNormal, -lightToEye ) );
				if( ( !lightIsMedium && cosAtLight <= 0 ) || ( !eyeIsMedium && cosAtEye <= 0 ) ) {
					continue;
				}

				Scalar G = 0;
				if( lightIsMedium && eyeIsMedium ) {
					G = BDPTUtilities::GeometricTermMediumMedium( lv.position, ev.position );
				} else if( lightIsMedium ) {
					G = BDPTUtilities::GeometricTermSurfaceMedium( ev.position, ev.geomNormal, lv.position );
				} else if( eyeIsMedium ) {
					G = BDPTUtilities::GeometricTermSurfaceMedium( lv.position, lv.geomNormal, ev.position );
				} else {
					G = BDPTUtilities::GeometricTerm( lv.position, lv.geomNormal, ev.position, ev.geomNormal );
				}
				if( G <= 0 ) {
					continue;
				}

				const Scalar lightBsdfDirPdfW =
					RISE::PathValueOps::EvalPdfAtVertex<Tag>( lv, wiAtLight, lightToEye, tag );
				const Scalar cameraBsdfDirPdfW =
					RISE::PathValueOps::EvalPdfAtVertex<Tag>( ev, woAtEye, -lightToEye, tag );

				const Scalar lightBsdfRevPdfW =
					RISE::PathValueOps::EvalPdfAtVertex<Tag>( lv, lightToEye, wiAtLight, tag );
				const Scalar cameraBsdfRevPdfW =
					RISE::PathValueOps::EvalPdfAtVertex<Tag>( ev, -lightToEye, woAtEye, tag );

				const Scalar cameraBsdfDirPdfA = lightIsMedium
					? BDPTUtilities::SolidAngleToAreaMedium( cameraBsdfDirPdfW, lv.sigma_t_scalar, distSq )
					: BDPTUtilities::SolidAngleToArea( cameraBsdfDirPdfW, cosAtLight, distSq );
				const Scalar lightBsdfDirPdfA = eyeIsMedium
					? BDPTUtilities::SolidAngleToAreaMedium( lightBsdfDirPdfW, ev.sigma_t_scalar, distSq )
					: BDPTUtilities::SolidAngleToArea( lightBsdfDirPdfW, cosAtEye, distSq );

				// DL-317: zero at a kept light-side entry (see the splat twin).
				// DL-467: each side's levels exist only within the OTHER
				// walk's depth caps (see "the depth-cap window" above).
				const VCMWindowed lightWin = LightSideWindow(
					lightVerts, lightMis, i, eyeCount[j], false, depthCaps, lightHanded );
				const VCMWindowed eyeWin = EyeSideWindow(
					eyeVerts, eyeMis, j, lightCount, false, depthCaps,
					EyeHandedCount( eyeCount, j, false ) );
				// DL-469: a medium endpoint's merge is the volume merge.
				const Scalar wLight = ( lv.isBSSRDFEntry || lightWin.none ) ? Scalar( 0 ) : cameraBsdfDirPdfA
					* ( VertexMergeFactorVC( VCMIntegrator::BoundaryVolumeNormalization(norm, lv), lightIsMedium )
					    + lightWin.mis.dVCM
					    + lightWin.mis.dVC * lightBsdfRevPdfW );
				const Scalar wCamera = eyeWin.none ? Scalar( 0 ) : lightBsdfDirPdfA
					* ( VertexMergeFactorVC( VCMIntegrator::BoundaryVolumeNormalization(norm, ev), eyeIsMedium )
					    + eyeWin.mis.dVCM
					    + eyeWin.mis.dVC * cameraBsdfRevPdfW );
				const Scalar weight = Scalar( 1 ) / ( VCMMis( wLight ) + VCMMis( Scalar( 1 ) ) + VCMMis( wCamera ) );

				// Media-aware connection transmittance — Pre-Phase-1
				// Piece 2 (2026-05-31).  Mirrors BDPT's s>=2,t>=2
				// site at BDPTIntegrator.cpp ~line 4445: the medium
				// state at the eye endpoint `ev` seeds the boundary
				// walk (the connection ray starts at `ev.position`
				// and traverses outward toward the light vertex).
				const typename Traits::value_type Tr_conn_int =
					EvalConnectionTr<Tag>(
						bdpt, ev.position, lv.position,
						scene, caster,
						ev.pMediumObject, ev.pMediumVol, tag, (sceneAlpha ? &boundaryHits : nullptr) );

				// DL-09: the connection segment's graded-index factor.
				const Scalar gradedScale = GradedIndexMedium::ConnectionScale(
					ev.pGradedMedium, ev.gradedIOR, lv.pGradedMedium, lv.gradedIOR );
				const typename Traits::value_type contrib =
					VertexThroughput<Tag>( lv, tag ) * fLight * ( G * ( weight * gradedScale ) ) * Tr_conn_int * fEye
					* VertexThroughput<Tag>( ev, tag );
				total = total + contrib;
			}
		}

		return total;
	}
}

RISEPel VCMIntegrator::EvaluateInteriorConnections(
	const IScene& scene,
	const IRayCaster& caster,
	const std::vector<BDPTVertex>& lightVerts,
	const std::vector<VCMMisQuantities>& lightMis,
	const std::vector<BDPTVertex>& eyeVerts,
	const std::vector<VCMMisQuantities>& eyeMis,
	const VCMNormalization& norm, ISampler* alphaSampler
	) const
{
    FallbackSampler alphaFallback( alphaSampler );
    ISampler& sampler = alphaFallback.Get();
	return EvaluateInteriorConnectionsImpl<PelTag>(
		scene, caster, *pGenerator, lightVerts, lightMis, eyeVerts, eyeMis, norm, PelTag{}, sampler );
}

//////////////////////////////////////////////////////////////////////
// ConvertEyeSubpath
//
// Symmetric to ConvertLightSubpath.  Differences:
//
//   - v[0] is CAMERA, not LIGHT.  Init uses InitCamera with
//     cameraPdfW = v[0].emissionPdfW (BDPT stores pdfCamDir here
//     via the Step 1 field population).
//   - The first bounce always applies the distance-squared term
//     to dVCM (applyDistSqToDVCM = true at i=1).  Cameras are
//     always at a finite point, so there's no infinite-light gate.
//   - No LightVertex is emitted; we write one VCMMisQuantities
//     per input BDPTVertex into outMis (parallel array).
//
// The output at outMis[i] is the state AFTER the geometric update
// at v[i] and BEFORE the BSDF-sampling update that prepares for
// v[i+1] — the same "at vertex i" state SmallVCM reads at
// connection / merge time.
//////////////////////////////////////////////////////////////////////
void VCMIntegrator::ConvertEyeSubpath(
	const std::vector<BDPTVertex>& verts,
	const VCMNormalization& norm,
	std::vector<VCMMisQuantities>& outMis
	)
{
	outMis.clear();
	const std::size_t n = verts.size();
	if( n == 0 ) {
		return;
	}
	outMis.resize( n );

	VCMMisQuantities mis;
	VCMTransfer xfer;	// DL-467: (dVC, dVM) step since the previous record

	for( std::size_t i = 0; i < n; i++ )
	{
		const BDPTVertex& v = verts[i];

		//
		// Initialization at the camera endpoint.
		//
		if( i == 0 )
		{
			if( v.type != BDPTVertex::CAMERA ) {
				// Malformed subpath — abandon.
				outMis.clear();
				return;
			}
			mis = InitCamera( v.emissionPdfW, norm );
			xfer.StampAndRestart( mis );
			outMis[0] = mis;
			continue;
		}

		//
		// Non-endpoint vertices: geometric update, then, if this
		// isn't the tail vertex, a BSDF-sampling update.
		//

		// BSSRDF / random-walk entry vertex: the jump the EYE sampled.
		// Its area density needs no edge Jacobian; the MIS state restarts
		// at the barrier (DL-317, see the comment near the top of this
		// file).
		if( v.isBSSRDFEntry ) {
			// DL-317: the jump is a barrier -- see BSSRDFEntryVertexState.
			mis = BSSRDFEntryVertexState();
			xfer.Reset( mis );
			xfer.StampAndRestart( mis );
			outMis[i] = mis;
			mis = ApplyBSSRDFEntryOnwardUpdate( verts, i, norm );
			xfer.Reset( mis );
			continue;
		}

		// MEDIUM vertices propagate both the geometric update (using
		// sigma_t_scalar) and the phase-function sampling update.
		//
		// IMPORTANT: we DO NOT skip on `pdfFwd <= 0`.  See the
		// matching comment in ConvertLightSubpath.
		const bool isMedium = ( v.type == BDPTVertex::MEDIUM );
		const bool skipRecurrence = ( v.type != BDPTVertex::SURFACE && !isMedium );

		const Scalar cosFix = isMedium ? v.sigma_t_scalar : v.cosAtGen;
		if( skipRecurrence || cosFix <= 0 ) {
			xfer.StampAndRestart( mis );
			outMis[i] = mis;
			continue;
		}

		const BDPTVertex& prev = verts[i - 1];
		const Vector3 step = Vector3Ops::mkVector3( v.position, prev.position );
		const Scalar distSq = Vector3Ops::SquaredModulus( step );
		if( distSq <= 0 ) {
			xfer.StampAndRestart( mis );
			outMis[i] = mis;
			continue;
		}

		// Eye-path geometric update always applies the
		// distance-squared term to dVCM (the camera is finite).
		mis = ApplyGeometricUpdate( mis, distSq, cosFix, /*applyDistSqToDVCM*/ true );
		xfer.ComposeGeometric( cosFix );

		xfer.StampAndRestart( mis );
		outMis[i] = mis;

		// Medium vertices: geometric update applied above.
		// Apply phase-function sampling update (mirrors light side).
		if( isMedium ) {
			if( i + 1 < n )
			{
				const BDPTVertex& next = verts[i + 1];
				const Vector3 nextStep = Vector3Ops::mkVector3( next.position, v.position );
				const Scalar nextDistSq = Vector3Ops::SquaredModulus( nextStep );
				if( nextDistSq > 0 && next.pdfFwd > 0 )
				{
					const Scalar nextDist = std::sqrt( nextDistSq );
					const Vector3 wo = nextStep * ( Scalar( 1 ) / nextDist );
					const Scalar cosThetaOutMed = v.sigma_t_scalar;

					const Scalar nextFactor = AreaToSolidAngleFactor( next, -wo );
					const Scalar bsdfDirPdfW = ( nextFactor > 0 )
						? next.pdfFwd * (next.pEnvLight ? Scalar(1) : nextDistSq) / nextFactor : Scalar( 0 );

					const Scalar invDist = ( distSq > 0 ) ? ( Scalar( 1 ) / std::sqrt( distSq ) ) : Scalar( 0 );
					const Vector3 dirPrevToCur = step * invDist;
					const Scalar prevFactor = AreaToSolidAngleFactor( prev, dirPrevToCur );
					const Scalar bsdfRevPdfW = ( prev.pdfRev > 0 && prevFactor > 0 )
						? prev.pdfRev * (prev.pEnvLight ? Scalar(1) : distSq) / prevFactor : Scalar( 0 );

					// Eye side ungated — see top-of-function comment.
					// DL-469: the merge at a medium vertex is the volume merge.
					const VCMNormalization localNorm = VCMIntegrator::BoundaryVolumeNormalization(norm, v);
					xfer.ComposeBsdf( mis, cosThetaOutMed, bsdfDirPdfW, bsdfRevPdfW, false, localNorm, true );
					mis = ApplyBsdfSamplingUpdate(
						mis, cosThetaOutMed, bsdfDirPdfW, bsdfRevPdfW,
						false, localNorm, true );
				}
			}
			continue;
		}

		// BSDF-sampling update: prepare for v[i+1] if it exists.
		if( i + 1 < n )
		{
			const BDPTVertex& next = verts[i + 1];
			const Vector3 nextStep = Vector3Ops::mkVector3( next.position, v.position );
			const Scalar nextDistSq = Vector3Ops::SquaredModulus( nextStep );
			if( nextDistSq <= 0 ) {
				continue;
			}
			const Scalar nextDist = std::sqrt( nextDistSq );
			const Vector3 wo = nextStep * ( Scalar( 1 ) / nextDist );
			// The recurrence tracks geometric area densities. The BSDF PDF
		// already contains its shading-frame sampling distribution.
		const Scalar cosThetaOut = AreaToSolidAngleFactor( v, wo );

			// DL-126: also treat a null-BSDF, non-connectible vertex as
			// opaque here -- see the light-subpath twin's comment above
			// for the derivation.
			if( v.isDelta || !v.isConnectible ) {
				xfer.ComposeBsdf( mis, cosThetaOut, Scalar( 0 ), Scalar( 0 ), true, norm );
				mis = ApplyBsdfSamplingUpdate(
					mis, cosThetaOut,
					Scalar( 0 ), Scalar( 0 ),
					true, norm );
				continue;
			}

			// Non-specular BSDF update.
			if( next.pdfFwd <= 0 ) {
				continue;
			}
			const Scalar nextFactor = AreaToSolidAngleFactor( next, -wo );
			if( nextFactor <= 0 ) {
				continue;
			}
			const Scalar bsdfDirPdfW_out = next.pdfFwd * (next.pEnvLight ? Scalar(1) : nextDistSq) / nextFactor;

			const Scalar invDist = ( distSq > 0 ) ? ( Scalar( 1 ) / std::sqrt( distSq ) ) : Scalar( 0 );
			const Vector3 dirPrevToCur = step * invDist;
			const Scalar prevFactor = AreaToSolidAngleFactor( prev, dirPrevToCur );

			Scalar bsdfRevPdfW_out = 0;
			if( prev.pdfRev > 0 && prevFactor > 0 ) {
				bsdfRevPdfW_out = prev.pdfRev * (prev.pEnvLight ? Scalar(1) : distSq) / prevFactor;
			}

			// Eye side ungated — see top-of-function comment.
			xfer.ComposeBsdf( mis, cosThetaOut, bsdfDirPdfW_out, bsdfRevPdfW_out, false, norm );
			mis = ApplyBsdfSamplingUpdate(
				mis, cosThetaOut,
				bsdfDirPdfW_out, bsdfRevPdfW_out,
				false, norm );
		}
	}
}

//////////////////////////////////////////////////////////////////////
// EvaluateMerges — strategy (vertex merging, density estimation)
//
// For each non-delta SURFACE eye vertex at index t >= 1, query the
// light vertex store within mMergeRadius.  For each candidate, evaluate
// the eye vertex's BSDF in the direction of the candidate's stored
// arrival direction (lv.wi) and accumulate the SmallVCM-weighted merge
// contribution.  After the inner loop, scale by mVmNormalization (the
// per-iteration density-estimation constant) and by the eye vertex's
// throughput.
//
// This strategy is a no-op when VM is disabled or when the merge radius
// is zero (both reduce mVmNormalization to zero).
//////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////
// EvaluateMergesImpl — templated body shared by Pel and NM variants.
// For NM, LightVertexThroughput<NMTag> projects the store's Pel
// throughput with an illuminant uplift at the eye sample's wavelength;
// the store holds Pel only because the light pass is not
// wavelength-matched to the eye pass (see
// VCMIntegrator::LightThroughputRadianceNM).
//////////////////////////////////////////////////////////////////////
namespace
{
	template<class Tag>
	typename SpectralValueTraits<Tag>::value_type EvaluateMergesImpl(
		const BDPTIntegrator& bdpt,
		const std::vector<BDPTVertex>& eyeVerts,
		const std::vector<VCMMisQuantities>& eyeMis,
		const LightVertexStore& store,
		const VCMNormalization& norm,
		const Tag& tag
		)
	{
		using Traits = SpectralValueTraits<Tag>;
		typename Traits::value_type total = Traits::zero();

		const bool surfaceMerging = MergingActive( norm );
		const bool volumeMerging = norm.mVolumeNormalization > 0;	// DL-469
		if( !surfaceMerging && !volumeMerging ) {
			return total;
		}
		if( eyeVerts.size() != eyeMis.size() || eyeVerts.size() < 2 ) {
			return total;
		}
		if( store.Size() == 0 || !store.IsBuilt() ) {
			return total;
		}

		static thread_local std::vector<LightVertex> candidates;
		if( candidates.capacity() < 256 ) {
			candidates.reserve( 256 );
		}

		// DL-380: eye-walk surface count of eyeVerts[0..i] (merge vertex
		// included) and the eye walk's caps, for the per-merge partition.
		const BDPTUtilities::EyeWalkCaps eyeCaps = VCMEyeWalkCaps( bdpt );
		const VCMDepthCaps depthCaps = MakeVCMDepthCaps( bdpt );	// DL-467
		static thread_local std::vector<VCMWalkCount> mergeEyeCount;
		EyePrefixCounts( eyeVerts, mergeEyeCount );
		const BDPTUtilities::BounceTypeCaps typeCaps = VCMBounceTypeCaps( bdpt );	// DL-471
		static thread_local std::vector<unsigned int> eyeSurface;
		eyeSurface.assign( eyeVerts.size(), 0u );
		for( std::size_t j = 1; j < eyeVerts.size(); j++ ) {
			eyeSurface[j] = eyeSurface[j - 1] + ( BDPTUtilities::CountsAsSurfaceHit( eyeVerts[j] ) ? 1u : 0u );
		}

		for( std::size_t i = 1; i < eyeVerts.size(); i++ )
		{
			const BDPTVertex& v = eyeVerts[i];

			// DL-469: volume merge at a medium eye vertex (see "volume
			// merging" near the top of this file).
			if( v.type == BDPTVertex::MEDIUM ) {
				if( !volumeMerging || !v.pPhaseFunc || !v.isConnectible ) {
					continue;
				}
				Vector3 woM = Vector3Ops::mkVector3( eyeVerts[i - 1].position, v.position );
				const Scalar woMDist = Vector3Ops::Magnitude( woM );
				if( woMDist < VCM_RAY_EPSILON ) {
					continue;
				}
				woM = woM * ( Scalar( 1 ) / woMDist );
				candidates.clear();
				const VCMNormalization localNorm = VCMIntegrator::BoundaryVolumeNormalization(norm, v);
				store.Query( v.position, localNorm.mVolumeMergeRadiusSq, candidates );
				if( candidates.empty() ) {
					continue;
				}
				const Scalar kernel = localNorm.mVolumeNormalization;			// 1 / (eta_v phi)
				const Scalar invMisV = Scalar( 1 ) / localNorm.mMisVolumeWeightFactor;	// 1 / (q eta_v phi)
				typename Traits::value_type volumeMerge = Traits::zero();
				for( std::size_t k = 0; k < candidates.size(); k++ )
				{
					const LightVertex& lv = candidates[k];
					if( ( lv.flags & kLVF_IsMedium ) == 0 ) {
						continue;
					}
					// Never merge across media (a light vertex in another
					// medium inside the ball is a different volume).
					if( lv.pObject != v.pMediumObject ) {
						continue;
					}
					// M is counted by both walks.
					if( lv.volumeBounces + v.volumeBounces > bdpt.GetStabilityConfig().maxVolumeBounce + 1 ) {
						continue;
					}
					// DL-471: per-path per-type caps (the medium merge point
					// counts no type); a path with an undeclared-type vertex at a
					// counted position is S0 / NEE's.
					if( typeCaps.active && ( !BDPTUtilities::TypeCapAdmits( BDPTUtilities::MergeTypeCapStatus( eyeVerts.data(),
							static_cast<unsigned int>( i ), lv.capCounts, lv.pathLength, typeCaps ) ) ||
							( lv.flags & kLVF_TypeSplitPrefix ) ||
						( i >= 2 && BDPTUtilities::AnyNeedsTypeSplit( eyeVerts.data(), 1, static_cast<unsigned int>( i - 1 ), typeCaps ) ) ) ) {
						continue;
					}
					// DL-317 / DL-380: as for a surface merge (below).
					if( ( lv.flags & kLVF_JumpCover ) &&
						BDPTUtilities::EyeWalkCanGenerate(
							static_cast<long long>( eyeSurface[i] ) + lv.jumpCoverSurface,
							static_cast<long long>( v.volumeBounces ) + lv.jumpCoverVolume,
							( lv.flags & kLVF_JumpCoverEscape ) != 0, eyeCaps ) )
					{
						continue;
					}
					const Vector3 wiAtEye = -lv.wi;
					const typename Traits::value_type phase =
						RISE::PathValueOps::EvalAreaBSDFAtVertex<Tag>( v, wiAtEye, woM, tag );
					if( PositiveMagnitude( phase ) <= 0 ) {
						continue;
					}
					const Scalar phaseDirPdfW = RISE::PathValueOps::EvalPdfAtVertex<Tag>( v, woM, wiAtEye, tag );
					const Scalar phaseRevPdfW = RISE::PathValueOps::EvalPdfAtVertex<Tag>( v, wiAtEye, woM, tag );
					VCMWalkCount lightBase;
					lightBase.surface = lv.lightSurface;
					lightBase.volume = lv.volumeBounces;
					const VCMWindowed eyeWin = EyeSideWindow( eyeVerts, eyeMis, i, lightBase, true, depthCaps,
						EyeHandedCount( mergeEyeCount, i, true ) );
					// DL-470: wLight's levels past the eye walk's caps removed.
					VCMMisCore lvMis = lv.mis;
					MergeLightSideWindow( lv, store.StepsOf( lv ), mergeEyeCount[i], depthCaps, lvMis.dVC, lvMis.dVM );
					const Scalar wLight = ( lvMis.dVCM + lvMis.dVC * phaseDirPdfW ) * invMisV;
					const Scalar wCamera = ( eyeWin.mis.dVCM + eyeWin.mis.dVC * phaseRevPdfW ) * invMisV;
					const Scalar weight = Scalar( 1 ) / ( VCMMis( wLight ) + VCMMis( Scalar( 1 ) ) + VCMMis( wCamera ) );
					volumeMerge = volumeMerge + phase * LightVertexThroughput<Tag>( lv, tag ) * weight;
				}
				total = total + VertexThroughput<Tag>( v, tag ) * InverseScatteringAt<Tag>( v, tag ) *
					volumeMerge * kernel;
				continue;
			}

			if( !surfaceMerging || v.type != BDPTVertex::SURFACE || !v.pMaterial ) {
				continue;
			}
			if( !v.isConnectible ) {
				continue;
			}

			const BDPTVertex& prev = eyeVerts[i - 1];
			Vector3 woAtEye = Vector3Ops::mkVector3( prev.position, v.position );
			const Scalar woDist = Vector3Ops::Magnitude( woAtEye );
			if( woDist < VCM_RAY_EPSILON ) {
				continue;
			}
			woAtEye = woAtEye * ( Scalar( 1 ) / woDist );

			candidates.clear();
			store.Query( v.position, norm.mMergeRadiusSq, candidates );
			if( candidates.empty() ) {
				continue;
			}

			typename Traits::value_type pixelMerge = Traits::zero();

			for( std::size_t k = 0; k < candidates.size(); k++ )
			{
				const LightVertex& lv = candidates[k];

				if( ( lv.flags & kLVF_IsConnectible ) == 0 || ( lv.flags & kLVF_IsMedium ) ) {
					continue;
				}

				if( lv.volumeBounces + v.volumeBounces > bdpt.GetStabilityConfig().maxVolumeBounce ) {
					continue;
				}
				// DL-471: per-path per-type caps (the merge point is priced
				// by the eye vertex's BSDF and counts its type unless it is
				// the free x_K, i.e. lv.pathLength == 1).
				// A path with an undeclared-type vertex at a counted position
				// (the merge point counts when lv.pathLength >= 2) is S0 / NEE's.
				BDPTUtilities::TypeCapPlan mergePlan;	// DL-481: a split merge point, applied below
				if( typeCaps.active && ( !BDPTUtilities::TypeCapAdmits( BDPTUtilities::MergeTypeCapPlan( eyeVerts.data(),
						static_cast<unsigned int>( i ), lv.capCounts, lv.pathLength, typeCaps, mergePlan ) ) ||
					( lv.flags & kLVF_TypeSplitPrefix ) ||
					( lv.pathLength >= 2 && BDPTUtilities::EndpointNeedsTypeSplit( v, typeCaps ) ) ||
					( i >= 2 && BDPTUtilities::AnyNeedsTypeSplit( eyeVerts.data(), 1, static_cast<unsigned int>( i - 1 ), typeCaps ) ) ) ) {
					continue;
				}
				// DL-317 / DL-380: a light vertex past an eye-coverable
				// light-side jump merges only when the eye walk cannot
				// generate the covering subpath (the light family then owns
				// the path).  The covering walk needs this eye subpath's own
				// surface hits plus `jumpCoverSurface` more.
				if( ( lv.flags & kLVF_JumpCover ) &&
					BDPTUtilities::EyeWalkCanGenerate(
						static_cast<long long>( eyeSurface[i] ) + lv.jumpCoverSurface,
						static_cast<long long>( v.volumeBounces ) + lv.jumpCoverVolume,
						( lv.flags & kLVF_JumpCoverEscape ) != 0, eyeCaps ) )
				{
					continue;
				}

				const Vector3 wiAtEye = -lv.wi;

				typename Traits::value_type cameraBsdf =
					RISE::PathValueOps::EvalAreaBSDFAtVertex<Tag>( v, wiAtEye, woAtEye, tag );
				if( PositiveMagnitude( cameraBsdf ) <= 0 ) {
					continue;
				}
				// DL-481: the merge point keeps only the lobe types the
				// per-type caps allow.
				if( mergePlan.splitEye ) {
					typename Traits::value_type fe[5];
					if( !RISE::PathValueOps::EvalAreaBSDFByTypeAtVertex<Tag>( v, wiAtEye, woAtEye, tag, fe ) ) {
						continue;
					}
					cameraBsdf = BDPTUtilities::AllowedTypeProduct<typename Traits::value_type>( mergePlan, typeCaps, fe, fe );
					if( PositiveMagnitude( cameraBsdf ) <= 0 ) {
						continue;
					}
				}
				const Scalar cameraBsdfDirPdfW =
					RISE::PathValueOps::EvalPdfAtVertex<Tag>( v, woAtEye, wiAtEye, tag );
				const Scalar cameraBsdfRevPdfW =
					RISE::PathValueOps::EvalPdfAtVertex<Tag>( v, wiAtEye, woAtEye, tag );

				// DL-470: wLight's deeper levels (the eye walk covering the
				// light subpath behind the merge) exist only while that walk
				// stays within its caps; the stored vertex's step records
				// (store.StepsOf) window them like LightSideWindow.
				// (Read through a VCMMisCore copy, the form the weight had
				// before DL-470: a render where no window cuts stays
				// bit-identical -- the code generation of the multiply-add
				// otherwise moved one sample by an ulp under -ffast-math.)
				VCMMisCore lvMis = lv.mis;
				MergeLightSideWindow( lv, store.StepsOf( lv ), mergeEyeCount[i], depthCaps, lvMis.dVC, lvMis.dVM );
				const Scalar wLight =
					lvMis.dVCM * norm.mMisVcWeightFactor
					+ lvMis.dVM * cameraBsdfDirPdfW;
				// DL-467: the light walk already reached the merge vertex
				// (level 1 is free); deeper levels hand eye vertices to it.
				VCMWalkCount mergeLightBase;
				mergeLightBase.surface = lv.lightSurface;
				mergeLightBase.volume = lv.volumeBounces;
				const VCMWindowed mergeEyeWin = EyeSideWindow( eyeVerts, eyeMis, i, mergeLightBase, true, depthCaps,
					EyeHandedCount( mergeEyeCount, i, true ) );
				const Scalar wCamera =
					mergeEyeWin.mis.dVCM * norm.mMisVcWeightFactor
					+ mergeEyeWin.mis.dVM * cameraBsdfRevPdfW;
				const Scalar weight = Scalar( 1 ) / ( VCMMis( wLight ) + VCMMis( Scalar( 1 ) ) + VCMMis( wCamera ) );

				pixelMerge = pixelMerge + cameraBsdf * LightVertexThroughput<Tag>( lv, tag ) * weight;
			}

			total = total + VertexThroughput<Tag>( v, tag ) * pixelMerge * norm.mVmNormalization;
		}

		return total;
	}
}

RISEPel VCMIntegrator::EvaluateMerges(
	const std::vector<BDPTVertex>& eyeVerts,
	const std::vector<VCMMisQuantities>& eyeMis,
	const LightVertexStore& store,
	const VCMNormalization& norm
	) const
{
	return EvaluateMergesImpl<PelTag>( *pGenerator, eyeVerts, eyeMis, store, norm, PelTag{} );
}

//////////////////////////////////////////////////////////////////////
// SPECTRAL (NM) VARIANTS
//
// These mirror the Pel evaluators but operate on a single wavelength.
// The recurrence (VCMMisQuantities, ConvertLightSubpath,
// ConvertEyeSubpath) is wavelength-independent and is reused from the
// Pel side — the NM variants read the SAME VCMMisQuantities arrays.
//
// Implementation note (updated Stage C slice 2): every SOURCE term is
// wavelength-aware.  `ILight::emittedRadianceNM` evaluates the light's
// own illuminant spectrum (EvalLightRadiance<NMTag>), and mesh
// luminaries (v.pLuminary->GetMaterial()->GetEmitter()) go through
// `IEmitter::emittedRadianceNM` (EvalEmitterRadiance<NMTag>).  The old
// "ILight is Pel-only, project to XYZ.Y" note is obsolete.
//
// The ONE remaining RGB → nm projection is the stored light-subpath
// throughput consumed by the merge estimator — the light pass is not
// wavelength-matched to the eye pass, so it cannot be traced per
// wavelength.  It is uplifted as an ILLUMINANT (not a luma scalar) so
// the VM strategies land on the same chroma as the VC ones; see
// `VCMIntegrator::LightThroughputRadianceNM` near the top of this file.
//////////////////////////////////////////////////////////////////////

//////////////////////////////////////////////////////////////////////
// EvaluateS0NM — thin forwarder to the templated EvaluateS0Impl with
// an NMTag(nm) context.  See the Pel-side EvaluateS0 comment block
// above for the algorithm and the SPECTRAL VARIANTS block for
// wavelength handling.
//////////////////////////////////////////////////////////////////////
Scalar VCMIntegrator::EvaluateS0NM(
	const IScene& scene,
	const IRayCaster& caster,
	const std::vector<BDPTVertex>& eyeVerts,
	const std::vector<VCMMisQuantities>& eyeMis,
	const VCMNormalization& /*norm*/,
	const Scalar nm
	) const
{
	return EvaluateS0Impl<NMTag>( *pGenerator, scene, caster, eyeVerts, eyeMis, NMTag( nm ) );
}

//////////////////////////////////////////////////////////////////////
// EvaluateNEENM — thin forwarder to the templated EvaluateNEEImpl.
//////////////////////////////////////////////////////////////////////
Scalar VCMIntegrator::EvaluateNEENM(
	const IScene& scene,
	const IRayCaster& caster,
	ISampler& sampler,
	const std::vector<BDPTVertex>& eyeVerts,
	const std::vector<VCMMisQuantities>& eyeMis,
	const VCMNormalization& norm,
	const Scalar nm
	) const
{
	return EvaluateNEEImpl<NMTag>(
		scene, caster, *pGenerator, sampler, eyeVerts, eyeMis, norm, NMTag( nm ) );
}

//////////////////////////////////////////////////////////////////////
// SplatLightSubpathToCameraNM — thin forwarder to the templated
// SplatLightSubpathToCameraImpl.  ToSplatRGB<NMTag> applies
// ColorUtils::XYZFromNM inside the template body.
//////////////////////////////////////////////////////////////////////
void VCMIntegrator::SplatLightSubpathToCameraNM(
	const std::vector<BDPTVertex>& lightVerts,
	const std::vector<VCMMisQuantities>& lightMis,
	const IScene& scene,
	const IRayCaster& caster,
	const ICamera& camera,
	const Point2& cameraLensSample,
	SplatFilm& splatFilm,
	const VCMNormalization& norm,
	const Scalar nm,
	const IPixelFilter* pixelFilter,
	const Scalar splatScale, ISampler* alphaSampler
	) const
{
    FallbackSampler alphaFallback( alphaSampler );
    ISampler& sampler = alphaFallback.Get();
	const IFilm* pFilm = scene.GetFilm();
	SplatLightSubpathToCameraImpl<NMTag>(
		lightVerts, lightMis, scene, caster, *pGenerator, camera, cameraLensSample,
		pFilm->GetWidth(), pFilm->GetHeight(),
		splatFilm, norm, pixelFilter, splatScale, NMTag( nm ), sampler );
}

//////////////////////////////////////////////////////////////////////
// EvaluateInteriorConnectionsNM — thin forwarder to
// EvaluateInteriorConnectionsImpl with an NMTag context.
//////////////////////////////////////////////////////////////////////
Scalar VCMIntegrator::EvaluateInteriorConnectionsNM(
	const IScene& scene,
	const IRayCaster& caster,
	const std::vector<BDPTVertex>& lightVerts,
	const std::vector<VCMMisQuantities>& lightMis,
	const std::vector<BDPTVertex>& eyeVerts,
	const std::vector<VCMMisQuantities>& eyeMis,
	const VCMNormalization& norm,
	const Scalar nm, ISampler* alphaSampler
	) const
{
    FallbackSampler alphaFallback( alphaSampler );
    ISampler& sampler = alphaFallback.Get();
	return EvaluateInteriorConnectionsImpl<NMTag>(
		scene, caster, *pGenerator, lightVerts, lightMis, eyeVerts, eyeMis, norm, NMTag( nm ), sampler );
}

//////////////////////////////////////////////////////////////////////
// EvaluateMergesNM
//
// Note: the LightVertexStore stores Pel throughputs (from the hero
// subpath the store was populated with).  For HWSS to work correctly,
// callers SHOULD repopulate the store at each wavelength — but for
// v1 we take the pragmatic shortcut of using the stored Pel
// throughput's luminance as the companion-wavelength proxy.  Mesh
// luminaries with strong spectral emission will still produce
// reasonable caustic merging from the hero pass; scenes that
// critically depend on wavelength-accurate merging should use a
// custom workflow or extend the store to hold per-wavelength
// throughputs.
//////////////////////////////////////////////////////////////////////
Scalar VCMIntegrator::EvaluateMergesNM(
	const std::vector<BDPTVertex>& eyeVerts,
	const std::vector<VCMMisQuantities>& eyeMis,
	const LightVertexStore& store,
	const VCMNormalization& norm,
	const Scalar nm
	) const
{
	return EvaluateMergesImpl<NMTag>( *pGenerator, eyeVerts, eyeMis, store, norm, NMTag( nm ) );
}
