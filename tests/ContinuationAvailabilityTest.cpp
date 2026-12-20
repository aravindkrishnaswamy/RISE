//////////////////////////////////////////////////////////////////////
//
//  ContinuationAvailabilityTest.cpp - Phase-B gate-3 immutable
//  continuation-closure and r42 two-availability regressions.
//
//////////////////////////////////////////////////////////////////////

#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>

#include "../src/Library/Interfaces/IContinuationClosure.h"
#include "../src/Library/Materials/IsotropicPhongMaterial.h"
#include "../src/Library/Materials/LambertianLuminaireMaterial.h"
#include "../src/Library/Materials/LambertianMaterial.h"
#include "../src/Library/Materials/OrenNayarMaterial.h"
#include "../src/Library/Materials/PhongLuminaireMaterial.h"
#include "../src/Library/Materials/GGXMaterial.h"
#include "../src/Library/Materials/CoatedMaterial.h"
#include "../src/Library/Materials/HairMaterial.h"
#include "../src/Library/Materials/DielectricMaterial.h"
#include "../src/Library/Materials/RoughDielectricMaterial.h"
#include "../src/Library/Materials/MixMaterial.h"
#include "../src/Library/Materials/Material.h"
#include "../src/Library/Painters/UniformColorPainter.h"
#include "../src/Library/Painters/UniformScalarPainter.h"
#include "../src/Library/Shaders/PathTracingIntegrator.h"
#include "../src/Library/Intersection/RayIntersectionGeometric.h"
#include "../src/Library/Utilities/IORStack.h"
#include "../src/Library/Utilities/PathTransportUtilities.h"
#include "../src/Library/Utilities/Reference.h"
#include "../src/Library/Utilities/StabilityConfig.h"
#include "../src/Library/Utilities/RandomNumbers.h"
#include "../src/Library/Utilities/IndependentSampler.h"

using namespace RISE;
using namespace RISE::Implementation;

namespace
{
	int passed = 0;
	int failed = 0;

	void Check( const bool condition, const char* label )
	{
		if( condition ) ++passed;
		else {
			++failed;
			std::cout << "FAIL: " << label << std::endl;
		}
	}

	void CheckNear(
		const Scalar actual, const Scalar expected,
		const Scalar tolerance, const char* label )
	{
		const bool ok = std::fabs(actual-expected) <= tolerance;
		Check(ok,label);
		if( !ok ) {
			std::cout << "  got " << actual << ", expected " << expected << std::endl;
		}
	}

	RayIntersectionGeometric MakeIntersection(
		const Vector3& shadingNormal = Vector3(0,0,1),
		const Vector3& rayDirection = Vector3(0,0,-1) )
	{
		const RasterizerState rast = {0,0};
		RayIntersectionGeometric ri(
			Ray(Point3(0,0,1),rayDirection),rast);
		ri.bHit = true;
		ri.ptIntersection = Point3(0,0,0);
		ri.vNormal = shadingNormal;
		ri.vGeomNormal = Vector3(0,0,1);
		ri.onb.CreateFromW(shadingNormal);
		return ri;
	}

	ContinuationPathState NoRouletteState()
	{
		ContinuationPathState state;
		state.pathDepth = 0;
		state.rrMinDepth = 3;
		state.rrThreshold = 0.05;
		state.importance = 1.0;
		return state;
	}

	Scalar BitsToScalar( const std::uint64_t bits )
	{
		volatile std::uint64_t runtimeBits = bits;
		const std::uint64_t copy = runtimeBits;
		Scalar value;
		std::memcpy(&value,&copy,sizeof(value));
		return value;
	}

	void CheckPelNear(
		const RISEPel& actual, const RISEPel& expected,
		const Scalar tolerance, const char* label )
	{
		CheckNear(actual[0],expected[0],tolerance,label);
		CheckNear(actual[1],expected[1],tolerance,label);
		CheckNear(actual[2],expected[2],tolerance,label);
	}

	class TestScalarPainter final :
		public virtual IScalarPainter,
		public virtual Reference
	{
		const ScalarTriple values;
		const bool variationHint;
	protected:
		~TestScalarPainter() override {}
	public:
		TestScalarPainter( const ScalarTriple& values_, const bool variationHint_ ) :
		  values(values_), variationHint(variationHint_) {}
		ScalarTriple GetValuesAt(
			const RayIntersectionGeometric& ) const override { return values; }
		Scalar GetValueAtNM(
			const RayIntersectionGeometric&, Scalar ) const override
		{
			return values.v[0];
		}
		bool HasPerChannelVariation() const override { return variationHint; }
	};

	class FixedSampler final : public ISampler
	{
	public:
		Scalar Get1D() override { return 0.0; }
		Point2 Get2D() override { return Point2(0.0,0.0); }
	};

	class ClosureCapableUnsupportedMaterial final :
		public virtual IMaterial,
		public virtual Reference
	{
	public:
		explicit ClosureCapableUnsupportedMaterial( IMaterial& base ) : base_(base)
		{
			base_.addref();
		}
		IBSDF* GetBSDF() const override { return base_.GetBSDF(); }
		ISPF* GetSPF() const override { return base_.GetSPF(); }
		IEmitter* GetEmitter() const override { return 0; }
		const IContinuationClosurePel* MakeContinuationClosurePel(
			const RayIntersectionGeometric& ri, const IORStack& ior,
			const ContinuationPathState& state ) const override
		{
			return base_.MakeContinuationClosurePel(ri,ior,state);
		}
		const IContinuationClosureNM* MakeContinuationClosureNM(
			const RayIntersectionGeometric& ri, const IORStack& ior,
			const Scalar nm, const ContinuationPathState& state ) const override
		{
			return base_.MakeContinuationClosureNM(ri,ior,nm,state);
		}
	protected:
		~ClosureCapableUnsupportedMaterial() override { base_.release(); }
	private:
		IMaterial& base_;
	};

	class DerivedLambertianLuminaireMaterial final :
		public LambertianLuminaireMaterial
	{
	public:
		DerivedLambertianLuminaireMaterial(
			const IPainter& emission, const IMaterial& base ) :
			LambertianLuminaireMaterial(emission,1.0,base) {}
	protected:
		~DerivedLambertianLuminaireMaterial() override = default;
	};

	class DerivedPhongLuminaireMaterial final :
		public PhongLuminaireMaterial
	{
	public:
		DerivedPhongLuminaireMaterial(
			const IPainter& emission, const IScalarPainter& exponent,
			const IMaterial& base ) :
			PhongLuminaireMaterial(emission,1.0,exponent,base) {}
	protected:
		~DerivedPhongLuminaireMaterial() override = default;
	};

	const ScatteredRay* FindDiffuseRay( const ScatteredRayContainer& rays )
	{
		for( unsigned int i=0; i<rays.Count(); ++i ) {
			if( rays[i].type==ScatteredRay::eRayDiffuse ) return &rays[i];
		}
		return 0;
	}

	void CheckClosureIdentity(
		const IContinuationClosurePel& expected,
		const IContinuationClosurePel& actual,
		const char* label )
	{
		const unsigned int mask = expected.GetLobeMask();
		Check(actual.GetLobeMask()==mask,label);
		const Vector3 directions[] = {
			Vector3(0,0,1),
			Vector3Ops::Normalize(Vector3(0.4,0.2,0.89)),
			Vector3Ops::Normalize(Vector3(-0.3,0.6,0.74))
		};
		for( const Vector3& direction : directions ) {
			CheckPelNear(actual.EvaluateSubset(mask,direction),
				expected.EvaluateSubset(mask,direction),0.0,label);
			CheckNear(actual.PdfMarginal(mask,direction),
				expected.PdfMarginal(mask,direction),0.0,label);
			CheckNear(actual.PdfReachMarginal(mask,direction),
				expected.PdfReachMarginal(mask,direction),0.0,label);
		}
		const Scalar lobeSamples[] = { 0.1, 0.6, 0.95 };
		for( unsigned int i=0; i<3; ++i ) {
			const Point2 directionSample(0.17+0.23*i,0.81-0.19*i);
			ContinuationSamplePel expectedSample, actualSample;
			const bool expectedOk = expected.SampleSubset(
				mask,lobeSamples[i],directionSample,0.2,false,expectedSample);
			const bool actualOk = actual.SampleSubset(
				mask,lobeSamples[i],directionSample,0.2,false,actualSample);
			Check(actualOk==expectedOk,label);
			if( expectedOk && actualOk ) {
				CheckNear(Vector3Ops::Magnitude(
					actualSample.ray.Dir()-expectedSample.ray.Dir()),0.0,0.0,label);
				CheckPelNear(actualSample.response,expectedSample.response,0.0,label);
				CheckPelNear(actualSample.throughput,expectedSample.throughput,0.0,label);
				CheckNear(actualSample.pdf,expectedSample.pdf,0.0,label);
				CheckNear(actualSample.reachPdf,expectedSample.reachPdf,0.0,label);
				Check(actualSample.lobe==expectedSample.lobe &&
					actualSample.horizonPassed==expectedSample.horizonPassed &&
					actualSample.rouletteSurvived==expectedSample.rouletteSurvived,label);
			}
		}
	}

	void CheckClosureIdentity(
		const IContinuationClosureNM& expected,
		const IContinuationClosureNM& actual,
		const char* label )
	{
		const unsigned int mask = expected.GetLobeMask();
		Check(actual.GetLobeMask()==mask,label);
		const Vector3 directions[] = {
			Vector3(0,0,1),
			Vector3Ops::Normalize(Vector3(0.4,0.2,0.89)),
			Vector3Ops::Normalize(Vector3(-0.3,0.6,0.74))
		};
		for( const Vector3& direction : directions ) {
			CheckNear(actual.EvaluateSubset(mask,direction),
				expected.EvaluateSubset(mask,direction),0.0,label);
			CheckNear(actual.PdfMarginal(mask,direction),
				expected.PdfMarginal(mask,direction),0.0,label);
			CheckNear(actual.PdfReachMarginal(mask,direction),
				expected.PdfReachMarginal(mask,direction),0.0,label);
		}
		const Scalar lobeSamples[] = { 0.1, 0.6, 0.95 };
		for( unsigned int i=0; i<3; ++i ) {
			const Point2 directionSample(0.17+0.23*i,0.81-0.19*i);
			ContinuationSampleNM expectedSample, actualSample;
			const bool expectedOk = expected.SampleSubset(
				mask,lobeSamples[i],directionSample,0.2,false,expectedSample);
			const bool actualOk = actual.SampleSubset(
				mask,lobeSamples[i],directionSample,0.2,false,actualSample);
			Check(actualOk==expectedOk,label);
			if( expectedOk && actualOk ) {
				CheckNear(Vector3Ops::Magnitude(
					actualSample.ray.Dir()-expectedSample.ray.Dir()),0.0,0.0,label);
				CheckNear(actualSample.response,expectedSample.response,0.0,label);
				CheckNear(actualSample.throughput,expectedSample.throughput,0.0,label);
				CheckNear(actualSample.pdf,expectedSample.pdf,0.0,label);
				CheckNear(actualSample.reachPdf,expectedSample.reachPdf,0.0,label);
				Check(actualSample.lobe==expectedSample.lobe &&
					actualSample.horizonPassed==expectedSample.horizonPassed &&
					actualSample.rouletteSurvived==expectedSample.rouletteSurvived,label);
			}
		}
	}

	void TestLuminaireAndClayClosureIdentity()
	{
		UniformColorPainter* rd = new UniformColorPainter(RISEPel(0.25));
		UniformColorPainter* rs = new UniformColorPainter(RISEPel(0.75));
		UniformColorPainter* emission = new UniformColorPainter(RISEPel(2.0));
		UniformScalarPainter* exponent = new UniformScalarPainter(9.0);
		IsotropicPhongMaterial* base = new IsotropicPhongMaterial(*rd,*rs,*exponent);
		LambertianLuminaireMaterial* lambertWrapper =
			new LambertianLuminaireMaterial(*emission,1.0,*base);
		PhongLuminaireMaterial* phongWrapper =
			new PhongLuminaireMaterial(*emission,1.0,*exponent,*base);

		Check(lambertWrapper->GetBSDF()==base->GetBSDF() &&
			lambertWrapper->GetSPF()==base->GetSPF(),
			"Lambertian luminaire delegates the exact base response and sampler");
		Check(phongWrapper->GetBSDF()==base->GetBSDF() &&
			phongWrapper->GetSPF()==base->GetSPF(),
			"Phong luminaire delegates the exact base response and sampler");
		Check(IsExactSupportedContinuationMaterial(lambertWrapper) &&
			IsExactSupportedContinuationMaterial(phongWrapper),
			"both exact luminaire wrappers recursively inherit supported closure status");
		DerivedLambertianLuminaireMaterial* derivedLambert =
			new DerivedLambertianLuminaireMaterial(*emission,*base);
		DerivedPhongLuminaireMaterial* derivedPhong =
			new DerivedPhongLuminaireMaterial(*emission,*exponent,*base);
		ClosureCapableUnsupportedMaterial* unsupportedBase =
			new ClosureCapableUnsupportedMaterial(*base);
		LambertianLuminaireMaterial* unsupportedLambertWrapper =
			new LambertianLuminaireMaterial(*emission,1.0,*unsupportedBase);
		PhongLuminaireMaterial* unsupportedPhongWrapper =
			new PhongLuminaireMaterial(
				*emission,1.0,*exponent,*unsupportedBase);
		Check(!IsExactSupportedContinuationMaterial(derivedLambert) &&
			!IsExactSupportedContinuationMaterial(derivedPhong),
			"derived luminaire wrappers cannot inherit exact allowlist status");
		Check(!IsExactSupportedContinuationMaterial(unsupportedLambertWrapper) &&
			!IsExactSupportedContinuationMaterial(unsupportedPhongWrapper),
			"exact luminaire wrappers remain unsupported over an unsupported base");
		const RayIntersectionGeometric redRi = MakeIntersection();
		const IORStack redIor(1.0);
		const ContinuationPathState redState = NoRouletteState();
		const IContinuationClosurePel* inheritedPel =
			derivedLambert->MakeContinuationClosurePel(redRi,redIor,redState);
		const IContinuationClosureNM* inheritedNM =
			unsupportedPhongWrapper->MakeContinuationClosureNM(
				redRi,redIor,550.0,redState);
		Check(inheritedPel && inheritedNM,
			"RED wrappers are closure-capable but rejected by the central exact allowlist");
		safe_release(inheritedPel); safe_release(inheritedNM);
		safe_release(unsupportedLambertWrapper);
		safe_release(unsupportedPhongWrapper);
		safe_release(unsupportedBase);
		safe_release(derivedLambert); safe_release(derivedPhong);

		const RayIntersectionGeometric ri = MakeIntersection();
		const IORStack ior(1.0);
		const ContinuationPathState state = NoRouletteState();
		const Scalar nm = 550.0;
		const IContinuationClosurePel* basePel =
			base->MakeContinuationClosurePel(ri,ior,state);
		const IContinuationClosureNM* baseNM =
			base->MakeContinuationClosureNM(ri,ior,nm,state);
		const IContinuationClosurePel* lambertPel =
			lambertWrapper->MakeContinuationClosurePel(ri,ior,state);
		const IContinuationClosureNM* lambertNM =
			lambertWrapper->MakeContinuationClosureNM(ri,ior,nm,state);
		const IContinuationClosurePel* phongPel =
			phongWrapper->MakeContinuationClosurePel(ri,ior,state);
		const IContinuationClosureNM* phongNM =
			phongWrapper->MakeContinuationClosureNM(ri,ior,nm,state);
		Check(basePel && baseNM && lambertPel && lambertNM && phongPel && phongNM,
			"base and both luminaire delegate closures construct in Pel and NM");
		if( basePel && lambertPel ) CheckClosureIdentity(
			*basePel,*lambertPel,"Lambertian luminaire Pel response/sample/Pdf identity");
		if( baseNM && lambertNM ) CheckClosureIdentity(
			*baseNM,*lambertNM,"Lambertian luminaire NM response/sample/Pdf identity");
		if( basePel && phongPel ) CheckClosureIdentity(
			*basePel,*phongPel,"Phong luminaire Pel response/sample/Pdf identity");
		if( baseNM && phongNM ) CheckClosureIdentity(
			*baseNM,*phongNM,"Phong luminaire NM response/sample/Pdf identity");
		safe_release(basePel); safe_release(baseNM);
		safe_release(lambertPel); safe_release(lambertNM);
		safe_release(phongPel); safe_release(phongNM);

		const IMaterial* clay = PathTracingIntegrator::CreateClayOverrideMaterial();
		Check(clay && typeid(*clay)==typeid(LambertianMaterial) &&
			IsExactSupportedContinuationMaterial(clay),
			"clay factory returns the exact allowlisted Lambertian material");
		if( clay ) {
			const IContinuationClosurePel* clayPel =
				clay->MakeContinuationClosurePel(ri,ior,state);
			const IContinuationClosureNM* clayNM =
				clay->MakeContinuationClosureNM(ri,ior,nm,state);
			Check(clayPel && clayNM,
				"clay factory constructs coherent Pel and NM closures");
			const Vector3 direction = Vector3Ops::Normalize(Vector3(0.3,0.4,0.866));
			if( clayPel ) {
				CheckPelNear(clayPel->EvaluateSubset(clayPel->GetLobeMask(),direction),
					clay->GetBSDF()->value(direction,ri),0.0,
					"clay Pel closure response is the factory BRDF response");
				CheckNear(clayPel->PdfMarginal(clayPel->GetLobeMask(),direction),
					clay->Pdf(direction,ri,ior),0.0,
					"clay Pel closure Pdf is the factory sampler Pdf");
				ContinuationSamplePel closureSample;
				FixedSampler sampler;
				ScatteredRayContainer rays;
				const bool sampled = clayPel->SampleSubset(
					clayPel->GetLobeMask(),0.0,Point2(0.0,0.0),0.0,false,
					closureSample);
				clay->GetSPF()->Scatter(ri,sampler,rays,ior);
				const ScatteredRay* spfSample = FindDiffuseRay(rays);
				const bool sameDirection = sampled && spfSample &&
					Vector3Ops::Magnitude(
						closureSample.ray.Dir()-spfSample->ray.Dir())==0.0;
				Check(sameDirection,
					"clay Pel closure sample direction is the factory SPF direction");
				if( sampled && spfSample ) {
					CheckPelNear(closureSample.throughput,spfSample->kray,0.0,
						"clay Pel closure sample throughput is the factory SPF weight");
					CheckNear(closureSample.pdf,spfSample->pdf,0.0,
						"clay Pel closure sampled Pdf is the factory SPF sampled Pdf");
				}
			}
			if( clayNM ) {
				CheckNear(clayNM->EvaluateSubset(clayNM->GetLobeMask(),direction),
					clay->GetBSDF()->valueNM(direction,ri,nm),0.0,
					"clay NM closure response is the factory BRDF response");
				CheckNear(clayNM->PdfMarginal(clayNM->GetLobeMask(),direction),
					clay->PdfNM(direction,ri,nm,ior),0.0,
					"clay NM closure Pdf is the factory sampler Pdf");
				ContinuationSampleNM closureSample;
				FixedSampler sampler;
				ScatteredRayContainer rays;
				const bool sampled = clayNM->SampleSubset(
					clayNM->GetLobeMask(),0.0,Point2(0.0,0.0),0.0,false,
					closureSample);
				clay->GetSPF()->ScatterNM(ri,sampler,nm,rays,ior);
				const ScatteredRay* spfSample = FindDiffuseRay(rays);
				const bool sameDirection = sampled && spfSample &&
					Vector3Ops::Magnitude(
						closureSample.ray.Dir()-spfSample->ray.Dir())==0.0;
				Check(sameDirection,
					"clay NM closure sample direction is the factory SPF direction");
				if( sampled && spfSample ) {
					CheckNear(closureSample.throughput,spfSample->krayNM,0.0,
						"clay NM closure sample throughput is the factory SPF weight");
					CheckNear(closureSample.pdf,spfSample->pdf,0.0,
						"clay NM closure sampled Pdf is the factory SPF sampled Pdf");
				}
			}
			safe_release(clayPel); safe_release(clayNM);
			safe_release(clay);
		}

		safe_release(lambertWrapper); safe_release(phongWrapper);
		safe_release(base);
		safe_release(rd); safe_release(rs);
		safe_release(emission); safe_release(exponent);
	}

	void TestR42AvailabilityReductionAndCaps()
	{
		const unsigned int all = eContinuationLobeDiffuse |
			eContinuationLobeGlossy;
		StabilityConfig config;
		ContinuationAvailability availability = ResolveContinuationAvailability(
			all,true,0,0,config);
		Check( availability.vertexMask==all && availability.marchMask==all,
			"non-terminal A_vertex and A_march reduce to the identical full mask" );

		availability = ResolveContinuationAvailability(all,false,0,0,config);
		Check( availability.vertexMask==eContinuationLobeNone &&
			availability.marchMask==all,
			"total-depth terminal suppresses A_vertex but preserves A_march" );

		config.maxDiffuseBounce = 0;
		availability = ResolveContinuationAvailability(all,true,0,0,config);
		Check( availability.vertexMask==eContinuationLobeGlossy &&
			availability.marchMask==eContinuationLobeGlossy,
			"diffuse per-type cap removes diffuse from both availability sets" );

		availability = ResolveContinuationAvailability(all,false,0,0,config);
		Check( availability.vertexMask==eContinuationLobeNone &&
			availability.marchMask==eContinuationLobeGlossy,
			"mixed total-depth and diffuse cap leaves only glossy source march" );

		config.maxGlossyBounce = 0;
		availability = ResolveContinuationAvailability(all,false,0,0,config);
		Check( availability.vertexMask==eContinuationLobeNone &&
			availability.marchMask==eContinuationLobeNone,
			"per-type caps can make A_march empty" );

		StabilityConfig mediumConfig;
		MediumContinuationAvailability mediumAvailability =
			ResolveMediumContinuationAvailability(true,0,mediumConfig);
		Check( mediumAvailability.vertexAllowed && mediumAvailability.marchAllowed,
			"non-terminal medium availability views are identical" );
		mediumAvailability = ResolveMediumContinuationAvailability(false,0,mediumConfig);
		Check( !mediumAvailability.vertexAllowed && mediumAvailability.marchAllowed,
			"total-depth terminal preserves the medium source-only march" );
		mediumConfig.maxVolumeBounce = 0;
		mediumAvailability = ResolveMediumContinuationAvailability(false,0,mediumConfig);
		Check( !mediumAvailability.vertexAllowed && !mediumAvailability.marchAllowed,
			"volume per-type cap removes the medium lobe from both views" );
	}

	void TestExtractedRouletteProbabilityMatchesDecision()
	{
		using PathTransportUtilities::EvaluateRussianRoulette;
		using PathTransportUtilities::RussianRouletteSurvivalProbability;
		CheckNear( RussianRouletteSurvivalProbability(
			2,3,0.05,0.02,0.1),1.0,0.0,
			"roulette probability is one before the minimum depth" );
		const Scalar intermediate = RussianRouletteSurvivalProbability(
			3,3,0.05,0.02,0.1);
		CheckNear( intermediate,0.2,1e-15,
			"roulette probability exposes the exact intermediate survival mass" );
		CheckNear( RussianRouletteSurvivalProbability(
			3,3,0.05,0.2,0.1),1.0,0.0,
			"roulette probability is capped at one" );

		const PathTransportUtilities::RussianRouletteResult survives =
			EvaluateRussianRoulette(3,3,0.05,0.02,0.1,0.19);
		Check( !survives.terminate && survives.survivalProb==intermediate &&
			std::fabs(1.0/survives.survivalProb-5.0)<=1e-15,
			"roulette decision uses the extracted probability for survival compensation" );
		const PathTransportUtilities::RussianRouletteResult terminates =
			EvaluateRussianRoulette(3,3,0.05,0.02,0.1,intermediate);
		Check( terminates.terminate && terminates.survivalProb==1.0,
			"roulette decision retains its boundary termination convention" );
	}

	template<class Closure>
	void TestPhongClosureCommon(
		const Closure& closure, const Scalar diffuseMass,
		const Scalar glossyMass, const char* prefix )
	{
		const unsigned int all = eContinuationLobeDiffuse |
			eContinuationLobeGlossy;
		Check( closure.GetLobeMask()==all, prefix );
		CheckNear(closure.GetSelectionMass(eContinuationLobeDiffuse),
			diffuseMass,1e-15,"Phong diffuse selection mass is captured");
		CheckNear(closure.GetSelectionMass(eContinuationLobeGlossy),
			glossyMass,1e-15,"Phong glossy selection mass is captured");
		const Vector3 direction(0,0,1);
		const Scalar totalMass = diffuseMass+glossyMass;
		const Scalar expectedPdf = diffuseMass/totalMass*INV_PI +
			glossyMass/totalMass*(10.0*INV_PI*0.5);
		CheckNear(closure.PdfMarginal(all,direction),expectedPdf,1e-14,
			"Phong marginal is the normalized full-lobe mixture");
		CheckNear(closure.PdfMarginal(eContinuationLobeDiffuse,direction),
			INV_PI,1e-15,"diffuse-only marginal renormalizes to cosine pdf");
		CheckNear(closure.PdfMarginal(eContinuationLobeGlossy,direction),
			10.0*INV_PI*0.5,1e-14,"glossy-only marginal renormalizes to Phong pdf");
	}

	void TestIsotropicPhongMixedSplitPelAndNM()
	{
		const RayIntersectionGeometric ri = MakeIntersection();
		const ContinuationPathState state = NoRouletteState();
		const IContinuationClosurePel* pel =
			CreateIsotropicPhongContinuationClosurePel(
				ri,RISEPel(0.2,0.4,0.1),RISEPel(0.6,0.1,0.2),9.0,state);
		const IContinuationClosureNM* nm =
			CreateIsotropicPhongContinuationClosureNM(ri,0.25,0.75,9.0,state);
		Check(pel!=0,"valid Pel IsotropicPhong closure is constructed");
		Check(nm!=0,"valid NM IsotropicPhong closure is constructed");
		if( pel ) TestPhongClosureCommon(*pel,0.4,0.6,
			"Pel Phong closure enumerates diffuse and glossy lobes");
		if( nm ) TestPhongClosureCommon(*nm,0.25,0.75,
			"NM Phong closure enumerates diffuse and glossy lobes");

		const Vector3 direction(0,0,1);
		if( pel ) {
			const RISEPel diffuse = pel->EvaluateSubset(
				eContinuationLobeDiffuse,direction);
			const RISEPel glossy = pel->EvaluateSubset(
				eContinuationLobeGlossy,direction);
			const RISEPel all = pel->EvaluateSubset(
				eContinuationLobeDiffuse|eContinuationLobeGlossy,direction);
			CheckPelNear(all,diffuse+glossy,1e-15,
				"Pel mixed-lobe f_A plus f_D split is exactly additive");

			StabilityConfig cap;
			cap.maxDiffuseBounce = 0;
			const ContinuationAvailability availability =
				ResolveContinuationAvailability(pel->GetLobeMask(),true,0,0,cap);
			CheckPelNear(pel->EvaluateSubset(availability.marchMask,direction),
				glossy,1e-15,"Pel allowed f_A contains only glossy response");
			CheckPelNear(pel->EvaluateSubset(
				pel->GetLobeMask()&~availability.marchMask,direction),
				diffuse,1e-15,"Pel capped diffuse response is NEE-only f_D");

			unsigned int diffuseSamples = 0;
			unsigned int glossySamples = 0;
			for( unsigned int i=0; i<1000; ++i ) {
				ContinuationSamplePel sample;
				const bool selected = pel->SampleSubset(
					pel->GetLobeMask(),(Scalar(i)+0.5)/1000.0,
					Point2(0.37,0.61),0.0,false,sample);
				Check(selected,"Pel mixed closure selects one lobe");
				if( selected && sample.horizonPassed ) {
					CheckNear(sample.pdf,pel->PdfMarginal(
						pel->GetLobeMask(),sample.ray.Dir()),1e-15,
						"Pel sampled PDF is the full allowed-lobe marginal");
					CheckNear(sample.reachPdf,sample.pdf,1e-15,
						"Pel no-RR sampled reach density equals marginal PDF");
				}
				if( sample.lobe==eContinuationLobeDiffuse ) ++diffuseSamples;
				if( sample.lobe==eContinuationLobeGlossy ) ++glossySamples;
			}
			Check(diffuseSamples==400 && glossySamples==600,
				"Pel lobe frequencies equal direction-independent 40/60 masses");
		}
		if( nm ) {
			const Scalar diffuse = nm->EvaluateSubset(
				eContinuationLobeDiffuse,direction);
			const Scalar glossy = nm->EvaluateSubset(
				eContinuationLobeGlossy,direction);
			const Scalar all = nm->EvaluateSubset(
				eContinuationLobeDiffuse|eContinuationLobeGlossy,direction);
			CheckNear(all,diffuse+glossy,1e-15,
				"mixed-lobe f_A plus f_D split is exactly additive");

			StabilityConfig cap;
			cap.maxDiffuseBounce = 0;
			const ContinuationAvailability availability =
				ResolveContinuationAvailability(nm->GetLobeMask(),true,0,0,cap);
			CheckNear(nm->EvaluateSubset(availability.marchMask,direction),
				glossy,1e-15,"allowed f_A contains only glossy response");
			CheckNear(nm->EvaluateSubset(
				nm->GetLobeMask()&~availability.marchMask,direction),
				diffuse,1e-15,"capped diffuse response is confined to NEE-only f_D");

			unsigned int diffuseSamples = 0;
			unsigned int glossySamples = 0;
			for( unsigned int i=0; i<1000; ++i ) {
				ContinuationSampleNM sample;
				const bool selected = nm->SampleSubset(
					nm->GetLobeMask(),(Scalar(i)+0.5)/1000.0,
					Point2(0.37,0.61),0.0,false,sample);
				Check(selected,"mixed closure selects one lobe");
				if( selected && sample.horizonPassed ) {
					CheckNear(sample.pdf,nm->PdfMarginal(
						nm->GetLobeMask(),sample.ray.Dir()),1e-15,
						"NM sampled PDF is the full allowed-lobe marginal");
					CheckNear(sample.reachPdf,sample.pdf,1e-15,
						"NM no-RR sampled reach density equals marginal PDF");
				}
				if( sample.lobe==eContinuationLobeDiffuse ) ++diffuseSamples;
				if( sample.lobe==eContinuationLobeGlossy ) ++glossySamples;
			}
			Check(diffuseSamples==250 && glossySamples==750,
				"NM lobe frequencies equal direction-independent 25/75 masses");
		}
		safe_release(pel);
		safe_release(nm);
	}

	template<class Closure>
	Scalar IntegrateGatedPdf(
		const Closure& closure, const unsigned int mask )
	{
		const unsigned int zSteps = 160;
		const unsigned int phiSteps = 320;
		Scalar sum = 0.0;
		for( unsigned int iz=0; iz<zSteps; ++iz ) {
			const Scalar z = -1.0+(Scalar(iz)+0.5)*(2.0/Scalar(zSteps));
			const Scalar radius = std::sqrt(r_max(Scalar(0),1.0-z*z));
			for( unsigned int ip=0; ip<phiSteps; ++ip ) {
				const Scalar phi = TWO_PI*(Scalar(ip)+0.5)/Scalar(phiSteps);
				const Vector3 direction(radius*std::cos(phi),radius*std::sin(phi),z);
				sum += closure.PdfMarginal(mask,direction);
			}
		}
		return sum*(4.0*PI/Scalar(zSteps*phiSteps));
	}

	template<class Closure, class Sample>
	Scalar MeasureHorizonNull(
		const Closure& closure, const unsigned int mask )
	{
		const unsigned int sampleCount = 50000;
		unsigned int nullCount = 0;
		for( unsigned int i=0; i<sampleCount; ++i ) {
			Sample sample;
			const Scalar u = (Scalar(i)+0.5)/Scalar(sampleCount);
			const Scalar v = std::fmod((Scalar(i)+0.5)*0.6180339887498948,1.0);
			const bool selected = closure.SampleSubset(
				mask,0.5,Point2(u,v),0.0,false,sample);
			Check(selected,"horizon fixture always selects its supported lobe");
			if( !sample.horizonPassed ) ++nullCount;
		}
		return Scalar(nullCount)/Scalar(sampleCount);
	}

	template<class Closure, class Sample>
	void GateHorizonNormalization(
		const Closure& closure, const char* label )
	{
		const unsigned int mask = closure.GetLobeMask();
		const Scalar continuous = IntegrateGatedPdf(closure,mask);
		const Scalar nullMass = MeasureHorizonNull<Closure,Sample>(closure,mask);
		CheckNear(continuous+nullMass,1.0,0.012,label);
	}

	void TestHorizonNormalizationPelAndNM()
	{
		const Vector3 tilted = Vector3Ops::Normalize(Vector3(0.8,0,0.6));
		const RayIntersectionGeometric ri = MakeIntersection(tilted);
		const ContinuationPathState state = NoRouletteState();
		const IContinuationClosurePel* lambertPel =
			CreateLambertianContinuationClosurePel(ri,RISEPel(0.5),state);
		const IContinuationClosureNM* lambertNM =
			CreateLambertianContinuationClosureNM(ri,0.5,state);
		const IContinuationClosurePel* orenPel =
			CreateOrenNayarContinuationClosurePel(
				ri,RISEPel(0.5),RISEPel(0.35),state);
		const IContinuationClosureNM* orenNM =
			CreateOrenNayarContinuationClosureNM(ri,0.5,0.35,state);
		const IContinuationClosurePel* phongPel =
			CreateIsotropicPhongContinuationClosurePel(
				ri,RISEPel(0.0),RISEPel(0.7),40.0,state);
		const IContinuationClosureNM* phongNM =
			CreateIsotropicPhongContinuationClosureNM(ri,0,0.7,40.0,state);
		Check(lambertPel && lambertNM && orenPel && orenNM && phongPel && phongNM,
			"all Pel/NM grazing horizon fixtures construct");
		if( lambertPel ) GateHorizonNormalization<
			IContinuationClosurePel,ContinuationSamplePel>(*lambertPel,
			"Pel Lambertian gated density plus sampled null mass normalizes");
		if( lambertNM ) GateHorizonNormalization<
			IContinuationClosureNM,ContinuationSampleNM>(*lambertNM,
			"NM Lambertian gated density plus sampled null mass normalizes");
		if( orenPel ) GateHorizonNormalization<
			IContinuationClosurePel,ContinuationSamplePel>(*orenPel,
			"Pel Oren-Nayar gated density plus sampled null mass normalizes");
		if( orenNM ) GateHorizonNormalization<
			IContinuationClosureNM,ContinuationSampleNM>(*orenNM,
			"NM Oren-Nayar gated density plus sampled null mass normalizes");
		if( phongPel ) GateHorizonNormalization<
			IContinuationClosurePel,ContinuationSamplePel>(*phongPel,
			"Pel Phong gated density plus sampled null mass normalizes");
		if( phongNM ) GateHorizonNormalization<
			IContinuationClosureNM,ContinuationSampleNM>(*phongNM,
			"NM Phong gated density plus sampled null mass normalizes");
		safe_release(lambertPel); safe_release(lambertNM);
		safe_release(orenPel); safe_release(orenNM);
		safe_release(phongPel); safe_release(phongNM);
	}

	void TestHorizonNullAndRouletteMass()
	{
		const Vector3 tilted = Vector3Ops::Normalize(Vector3(0.8,0,0.6));
		const RayIntersectionGeometric tiltedRi = MakeIntersection(tilted);
		const ContinuationPathState noRR = NoRouletteState();
		const IContinuationClosureNM* tiltedClosure =
			CreateLambertianContinuationClosureNM(tiltedRi,0.5,noRR);
		const Vector3 belowGeometric = Vector3Ops::Normalize(Vector3(1,0,-0.1));
		Check( tiltedClosure &&
			tiltedClosure->BasePdf(eContinuationLobeDiffuse,belowGeometric)>0.0,
			"tilted Lambertian base law has support before geometric gate" );
		Check( tiltedClosure &&
			!tiltedClosure->PassesHorizon(eContinuationLobeDiffuse,belowGeometric) &&
			tiltedClosure->PdfMarginal(eContinuationLobeDiffuse,belowGeometric)==0.0 &&
			tiltedClosure->EvaluateSubset(eContinuationLobeDiffuse,belowGeometric)==0.0,
			"geometric horizon produces an explicit zero-density null outcome" );
		safe_release(tiltedClosure);

		ContinuationPathState rr;
		rr.pathDepth = 3;
		rr.rrMinDepth = 3;
		rr.rrThreshold = 2.0;
		rr.importance = 1.0;
		const RayIntersectionGeometric ri = MakeIntersection();
		const IContinuationClosureNM* closure =
			CreateLambertianContinuationClosureNM(ri,0.5,rr);
		const IContinuationClosurePel* pelClosure =
			CreateLambertianContinuationClosurePel(ri,RISEPel(0.5),rr);
		if( closure ) {
			const Scalar pdf = INV_PI;
			CheckNear(closure->PdfMarchMarginal(
				eContinuationLobeDiffuse,Vector3(0,0,1)),pdf,1e-15,
				"ordinary terminal march density omits RR but keeps deterministic support");
			CheckNear(closure->PdfReachMarginal(
				eContinuationLobeDiffuse,Vector3(0,0,1)),pdf*0.25,1e-15,
				"reach density includes the exact RR survival mass");
			ContinuationSampleNM survive;
			closure->SampleSubset(eContinuationLobeDiffuse,0.4,
				Point2(0,0),0.2,true,survive);
			Check(survive.horizonPassed && survive.rouletteSurvived,
				"RR sample below survival atom continues");
			CheckNear(survive.survivalProbability,0.25,1e-15,
				"sample records RR survival probability");
			CheckNear(survive.throughput,2.0,1e-15,
				"surviving continuation applies one reciprocal-RR compensation");

			ContinuationSampleNM terminate;
			closure->SampleSubset(eContinuationLobeDiffuse,0.4,
				Point2(0,0),0.3,true,terminate);
			Check(terminate.horizonPassed && !terminate.rouletteSurvived,
				"RR sample above survival atom terminates");

			ContinuationSampleNM terminalMarch;
			closure->SampleSubset(eContinuationLobeDiffuse,0.4,
				Point2(0,0),0.99,false,terminalMarch);
			Check(terminalMarch.rouletteSurvived &&
				terminalMarch.survivalProbability==1.0 &&
				terminalMarch.reachPdf==terminalMarch.pdf,
				"total-depth A_march sample omits roulette survival exactly");
			CheckNear(terminalMarch.throughput,0.5,1e-15,
				"source-only terminal segment keeps unamplified throughput");
		}
		if( pelClosure ) {
			const unsigned int diffuse = eContinuationLobeDiffuse;
			const Vector3 direction(0,0,1);
			CheckNear(pelClosure->PdfMarchMarginal(diffuse,direction),
				INV_PI,1e-15,
				"Pel ordinary terminal march density omits RR but keeps deterministic support");
			CheckNear(pelClosure->PdfReachMarginal(diffuse,direction),
				INV_PI*0.25,1e-15,
				"Pel reach density includes the exact RR survival mass");
			ContinuationSamplePel survive;
			pelClosure->SampleSubset(diffuse,0.4,Point2(0,0),0.2,true,survive);
			Check(survive.horizonPassed && survive.rouletteSurvived,
				"Pel RR sample below survival atom continues");
			CheckNear(survive.pdf,pelClosure->PdfMarginal(
				diffuse,survive.ray.Dir()),1e-15,
				"Pel RR sample records the full marginal PDF");
			CheckNear(survive.reachPdf,survive.pdf*0.25,1e-15,
				"Pel sampled reach PDF contains exactly one survival factor");
			CheckPelNear(survive.throughput,RISEPel(2.0),1e-15,
				"Pel surviving continuation applies reciprocal-RR compensation");
			ContinuationSamplePel terminate;
			pelClosure->SampleSubset(diffuse,0.4,Point2(0,0),0.3,true,terminate);
			Check(terminate.horizonPassed && !terminate.rouletteSurvived,
				"Pel RR sample above survival atom terminates");
			ContinuationSamplePel terminalMarch;
			pelClosure->SampleSubset(diffuse,0.4,Point2(0,0),0.99,false,
				terminalMarch);
			Check(terminalMarch.rouletteSurvived &&
				terminalMarch.survivalProbability==1.0 &&
				terminalMarch.reachPdf==terminalMarch.pdf,
				"Pel total-depth A_march sample omits roulette survival exactly");
			CheckPelNear(terminalMarch.throughput,RISEPel(0.5),1e-15,
				"Pel source-only terminal segment keeps unamplified throughput");
		}
		safe_release(closure);
		safe_release(pelClosure);
	}

	void TestSingleDiffuseMassAndBRDFGrazingPredicates()
	{
		const ContinuationPathState state = NoRouletteState();
		const RayIntersectionGeometric ri = MakeIntersection();
		const IContinuationClosurePel* lambertPel =
			CreateLambertianContinuationClosurePel(ri,RISEPel(0.2,0.7,0.4),state);
		const IContinuationClosureNM* lambertNM =
			CreateLambertianContinuationClosureNM(ri,0.2,state);
		const IContinuationClosurePel* orenPel =
			CreateOrenNayarContinuationClosurePel(
				ri,RISEPel(0.3),RISEPel(0.25),state);
		const IContinuationClosureNM* orenNM =
			CreateOrenNayarContinuationClosureNM(ri,0.3,0.25,state);
		Check(lambertPel && lambertPel->GetSelectionMass(
			eContinuationLobeDiffuse)==1.0,
			"Pel Lambertian single diffuse class has pinned mass one");
		Check(lambertNM && lambertNM->GetSelectionMass(
			eContinuationLobeDiffuse)==1.0,
			"NM Lambertian single diffuse class has pinned mass one");
		Check(orenPel && orenPel->GetSelectionMass(
			eContinuationLobeDiffuse)==1.0,
			"Pel Oren-Nayar single diffuse class has pinned mass one");
		Check(orenNM && orenNM->GetSelectionMass(
			eContinuationLobeDiffuse)==1.0,
			"NM Oren-Nayar single diffuse class has pinned mass one");

		const Vector3 grazing = Vector3Ops::Normalize(
			Vector3(1,0,NEARZERO*0.5));
		Check(lambertPel && lambertPel->BasePdf(
			eContinuationLobeDiffuse,grazing)>0.0 &&
			ColorMath::MaxValue(lambertPel->EvaluateSubset(
				eContinuationLobeDiffuse,grazing))==0.0,
			"Pel Lambertian keeps sampler support but matches BRDF response at grazing");
		Check(lambertNM && lambertNM->BasePdf(
			eContinuationLobeDiffuse,grazing)>0.0 &&
			lambertNM->EvaluateSubset(eContinuationLobeDiffuse,grazing)==0.0,
			"NM Lambertian keeps sampler support but matches BRDF response at grazing");
		const IContinuationClosurePel* phongPel =
			CreateIsotropicPhongContinuationClosurePel(
				ri,RISEPel(0.3),RISEPel(0.7),9.0,state);
		const IContinuationClosureNM* phongNM =
			CreateIsotropicPhongContinuationClosureNM(ri,0.3,0.7,9.0,state);
		Check(phongPel && ColorMath::MaxValue(phongPel->EvaluateSubset(
			eContinuationLobeDiffuse|eContinuationLobeGlossy,grazing))==0.0,
			"Pel Phong response matches the BRDF outgoing grazing predicate");
		Check(phongNM && phongNM->EvaluateSubset(
			eContinuationLobeDiffuse|eContinuationLobeGlossy,grazing)==0.0,
			"NM Phong response matches the BRDF outgoing grazing predicate");

		const RayIntersectionGeometric viewGrazing = MakeIntersection(
			Vector3(0,0,1),Vector3Ops::Normalize(Vector3(1,0,-NEARZERO*0.5)));
		const IContinuationClosureNM* viewLambert =
			CreateLambertianContinuationClosureNM(viewGrazing,0.5,state);
		const IContinuationClosureNM* viewPhong =
			CreateIsotropicPhongContinuationClosureNM(viewGrazing,0.3,0.7,9.0,state);
		Check(viewLambert && viewLambert->EvaluateSubset(
			eContinuationLobeDiffuse,Vector3(0,0,1))==0.0,
			"Lambertian closure matches the BRDF invalid grazing-view branch");
		Check(viewPhong && viewPhong->EvaluateSubset(
			eContinuationLobeDiffuse|eContinuationLobeGlossy,Vector3(0,0,1))==0.0,
			"Phong closure matches the BRDF invalid grazing-view branch");

		safe_release(lambertPel); safe_release(lambertNM);
		safe_release(orenPel); safe_release(orenNM);
		safe_release(phongPel); safe_release(phongNM);
		safe_release(viewLambert); safe_release(viewPhong);
	}

	void TestMaterialResponseAndMixedSamplingIdentity()
	{
		UniformColorPainter* rd = new UniformColorPainter(RISEPel(0.25));
		UniformColorPainter* rs = new UniformColorPainter(RISEPel(0.75));
		UniformScalarPainter* exponent = new UniformScalarPainter(9.0);
		UniformScalarPainter* roughness = new UniformScalarPainter(0.35);
		rd->addref(); rs->addref(); exponent->addref(); roughness->addref();
		IsotropicPhongMaterial* phong = new IsotropicPhongMaterial(*rd,*rs,*exponent);
		OrenNayarMaterial* oren = new OrenNayarMaterial(*rd,*roughness);
		OrenNayarMaterial* eon = new OrenNayarMaterial(*rd,*roughness,true);
		phong->addref(); oren->addref(); eon->addref();
		const IORStack ior(1.0);
		const ContinuationPathState state = NoRouletteState();
		const Scalar nmValue = 550.0;
		const Vector3 directions[] = {
			Vector3(0,0,1),
			Vector3Ops::Normalize(Vector3(0.6,0.2,0.77)),
			Vector3Ops::Normalize(Vector3(-0.4,0.5,0.76))
		};
		for( unsigned int face=0; face<2; ++face ) {
			const Vector3 rayDirection = face==0 ? Vector3(0,0,-1) : Vector3(0,0,1);
			const RayIntersectionGeometric ri = MakeIntersection(
				Vector3(0,0,1),rayDirection);
			const IContinuationClosurePel* phongPel =
				phong->MakeContinuationClosurePel(ri,ior,state);
			const IContinuationClosureNM* phongNM =
				phong->MakeContinuationClosureNM(ri,ior,nmValue,state);
			const IContinuationClosurePel* orenPel =
				oren->MakeContinuationClosurePel(ri,ior,state);
			const IContinuationClosureNM* orenNM =
				oren->MakeContinuationClosureNM(ri,ior,nmValue,state);
			const IContinuationClosurePel* eonPel =
				eon->MakeContinuationClosurePel(ri,ior,state);
			const IContinuationClosureNM* eonNM =
				eon->MakeContinuationClosureNM(ri,ior,nmValue,state);
			Check(phongPel && phongNM && orenPel && orenNM && eonPel && eonNM,
				"material-owned Pel/NM response fixtures construct");
			for( const Vector3& frontDirection : directions ) {
				const Vector3 direction = face==0 ? frontDirection : -frontDirection;
				if( phongPel ) CheckPelNear(phongPel->EvaluateSubset(
					phongPel->GetLobeMask(),direction),
					phong->GetBSDF()->value(direction,ri),1e-14,
					"Pel Phong closure response equals renderer BRDF");
				if( phongNM ) CheckNear(phongNM->EvaluateSubset(
					phongNM->GetLobeMask(),direction),
					phong->GetBSDF()->valueNM(direction,ri,nmValue),1e-14,
					"NM Phong closure response equals renderer BRDF");
				if( orenPel ) CheckPelNear(orenPel->EvaluateSubset(
					orenPel->GetLobeMask(),direction),
					oren->GetBSDF()->value(direction,ri),1e-14,
					"Pel Oren-Nayar closure response equals renderer BRDF");
				if( orenNM ) CheckNear(orenNM->EvaluateSubset(
					orenNM->GetLobeMask(),direction),
					oren->GetBSDF()->valueNM(direction,ri,nmValue),1e-14,
					"NM Oren-Nayar closure response equals renderer BRDF");
				if( eonPel ) CheckPelNear(eonPel->EvaluateSubset(
					eonPel->GetLobeMask(),direction),
					eon->GetBSDF()->value(direction,ri),1e-14,
					"Pel energy-preserving Oren-Nayar closure response equals renderer BRDF");
				if( eonNM ) CheckNear(eonNM->EvaluateSubset(
					eonNM->GetLobeMask(),direction),
					eon->GetBSDF()->valueNM(direction,ri,nmValue),1e-14,
					"NM energy-preserving Oren-Nayar closure response equals renderer BRDF");
			}
			// The two models differ off the normal at this roughness, so the
			// EON rows above are not the classic rows again.
			if( face==0 && eonPel && orenPel ) Check( std::fabs(
				eonPel->EvaluateSubset(eonPel->GetLobeMask(),directions[1])[0] -
				orenPel->EvaluateSubset(orenPel->GetLobeMask(),directions[1])[0] ) > 1e-4,
				"EON closure is not the classic closure" );
			safe_release(phongPel); safe_release(phongNM);
			safe_release(orenPel); safe_release(orenNM);
			safe_release(eonPel); safe_release(eonNM);
		}

		const RayIntersectionGeometric front = MakeIntersection();
		const IContinuationClosurePel* pel =
			phong->MakeContinuationClosurePel(front,ior,state);
		const IContinuationClosureNM* nm =
			phong->MakeContinuationClosureNM(front,ior,nmValue,state);
		Scalar pelDiffuseZ = 0.0, pelGlossyZ = 0.0;
		Scalar nmDiffuseZ = 0.0, nmGlossyZ = 0.0;
		unsigned int pelDiffuseCount = 0, pelGlossyCount = 0;
		unsigned int nmDiffuseCount = 0, nmGlossyCount = 0;
		const unsigned int sampleCount = 20000;
		for( unsigned int i=0; i<sampleCount; ++i ) {
			const Scalar uLobe = std::fmod((Scalar(i)+0.5)*0.7548776662466927,1.0);
			const Point2 uDirection(
				(Scalar(i)+0.5)/Scalar(sampleCount),
				std::fmod((Scalar(i)+0.5)*0.5698402909980532,1.0));
			if( pel ) {
				ContinuationSamplePel sample;
				pel->SampleSubset(pel->GetLobeMask(),uLobe,uDirection,0,false,sample);
				if( sample.lobe==eContinuationLobeDiffuse ) {
					pelDiffuseZ += sample.ray.Dir().z; ++pelDiffuseCount;
				} else { pelGlossyZ += sample.ray.Dir().z; ++pelGlossyCount; }
			}
			if( nm ) {
				ContinuationSampleNM sample;
				nm->SampleSubset(nm->GetLobeMask(),uLobe,uDirection,0,false,sample);
				if( sample.lobe==eContinuationLobeDiffuse ) {
					nmDiffuseZ += sample.ray.Dir().z; ++nmDiffuseCount;
				} else { nmGlossyZ += sample.ray.Dir().z; ++nmGlossyCount; }
			}
		}
		const Scalar diffuseMean = 2.0/3.0;
		const Scalar glossyMean = 10.0/11.0;
		CheckNear(pelDiffuseZ/Scalar(pelDiffuseCount),diffuseMean,0.006,
			"Pel mixed sample's diffuse label follows its cosine base law");
		CheckNear(pelGlossyZ/Scalar(pelGlossyCount),glossyMean,0.006,
			"Pel mixed sample's glossy label follows its Phong base law");
		CheckNear(nmDiffuseZ/Scalar(nmDiffuseCount),diffuseMean,0.006,
			"NM mixed sample's diffuse label follows its cosine base law");
		CheckNear(nmGlossyZ/Scalar(nmGlossyCount),glossyMean,0.006,
			"NM mixed sample's glossy label follows its Phong base law");
		safe_release(pel); safe_release(nm);
		safe_release(phong); safe_release(oren); safe_release(eon);
		safe_release(rd); safe_release(rs);
		safe_release(exponent); safe_release(roughness);
	}

	void TestPhongTiltedNormalSamplingIdentity()
	{
		UniformColorPainter* rd = new UniformColorPainter(RISEPel(1.0));
		UniformColorPainter* rs = new UniformColorPainter(RISEPel(0.0));
		UniformScalarPainter* exponent = new UniformScalarPainter(9.0);
		rd->addref(); rs->addref(); exponent->addref();
		IsotropicPhongMaterial* material =
			new IsotropicPhongMaterial(*rd,*rs,*exponent);
		material->addref();

		const Vector3 shadingNormal =
			Vector3Ops::Normalize(Vector3(0.8,0.0,0.6));
		const Vector3 rayDirection =
			Vector3Ops::Normalize(Vector3(1.0,0.0,-0.1));
		const RayIntersectionGeometric ri =
			MakeIntersection(shadingNormal,rayDirection);
		Check(Vector3Ops::Dot(rayDirection,ri.vGeomNormal)<0.0 &&
			Vector3Ops::Dot(rayDirection,ri.onb.w())>0.0,
			"tilted-normal fixture makes geometric and shading side predicates disagree");

		const IORStack ior(1.0);
		const ContinuationPathState state = NoRouletteState();
		const IContinuationClosurePel* pel =
			material->MakeContinuationClosurePel(ri,ior,state);
		const IContinuationClosureNM* nm =
			material->MakeContinuationClosureNM(ri,ior,550.0,state);
		ContinuationSamplePel pelSample;
		ContinuationSampleNM nmSample;
		const bool pelSelected = pel && pel->SampleSubset(
			eContinuationLobeDiffuse,0.0,Point2(0.0,0.0),0.0,false,pelSample);
		const bool nmSelected = nm && nm->SampleSubset(
			eContinuationLobeDiffuse,0.0,Point2(0.0,0.0),0.0,false,nmSample);

		FixedSampler pelSampler;
		FixedSampler nmSampler;
		ScatteredRayContainer pelRays;
		ScatteredRayContainer nmRays;
		material->GetSPF()->Scatter(ri,pelSampler,pelRays,ior);
		material->GetSPF()->ScatterNM(ri,nmSampler,550.0,nmRays,ior);
		const ScatteredRay* pelDiffuse = FindDiffuseRay(pelRays);
		const ScatteredRay* nmDiffuse = FindDiffuseRay(nmRays);

		Check(pelSelected && pelSample.horizonPassed && pelDiffuse,
			"Pel tilted-normal closure and SPF both produce the diffuse continuation");
		Check(nmSelected && nmSample.horizonPassed && nmDiffuse,
			"NM tilted-normal closure and SPF both produce the diffuse continuation");
		if( pelSelected && pelDiffuse ) {
			CheckNear(Vector3Ops::Magnitude(pelSample.ray.Dir()-pelDiffuse->ray.Dir()),
				0.0,1e-15,
				"Pel tilted-normal closure samples the exact SPF diffuse direction");
			CheckNear(pelSample.pdf,pel->PdfMarginal(
				eContinuationLobeDiffuse,pelSample.ray.Dir()),1e-15,
				"Pel tilted-normal sampled direction matches its recorded marginal");
		}
		if( nmSelected && nmDiffuse ) {
			CheckNear(Vector3Ops::Magnitude(nmSample.ray.Dir()-nmDiffuse->ray.Dir()),
				0.0,1e-15,
				"NM tilted-normal closure samples the exact SPF diffuse direction");
			CheckNear(nmSample.pdf,nm->PdfMarginal(
				eContinuationLobeDiffuse,nmSample.ray.Dir()),1e-15,
				"NM tilted-normal sampled direction matches its recorded marginal");
		}

		safe_release(pel); safe_release(nm);
		safe_release(material);
		safe_release(rd); safe_release(rs); safe_release(exponent);
	}

	void TestDeterministicZeroContinuationGate()
	{
		const RayIntersectionGeometric ri = MakeIntersection();
		const ContinuationPathState state = NoRouletteState();
		const IContinuationClosurePel* zeroPel =
			CreateLambertianContinuationClosurePel(ri,RISEPel(0.0),state);
		const IContinuationClosureNM* zeroNM =
			CreateLambertianContinuationClosureNM(ri,0.0,state);
		const Vector3 direction(0,0,1);
		Check(zeroPel && zeroPel->PdfReachMarginal(
			eContinuationLobeDiffuse,direction)==0.0,
			"Pel exact-zero response removes march reach density before RR");
		Check(zeroPel && zeroPel->PdfMarchMarginal(
			eContinuationLobeDiffuse,direction)==0.0,
			"Pel exact-zero response removes terminal roulette-free march density");
		Check(zeroNM && zeroNM->PdfReachMarginal(
			eContinuationLobeDiffuse,direction)==0.0,
			"NM exact-zero response removes march reach density before RR");
		Check(zeroNM && zeroNM->PdfMarchMarginal(
			eContinuationLobeDiffuse,direction)==0.0,
			"NM exact-zero response removes terminal roulette-free march density");
		safe_release(zeroPel); safe_release(zeroNM);

		const Scalar tiny = NEARZERO*0.5;
		const IContinuationClosurePel* pel =
			CreateLambertianContinuationClosurePel(ri,RISEPel(tiny),state);
		const IContinuationClosureNM* nm =
			CreateLambertianContinuationClosureNM(ri,tiny,state);
		Check(pel && pel->PdfReachMarginal(
			eContinuationLobeDiffuse,direction)>0.0,
			"Pel positive response below NEARZERO retains march reach support");
		Check(pel && pel->PdfMarchMarginal(
			eContinuationLobeDiffuse,direction)>0.0,
			"Pel positive response below NEARZERO retains terminal march support");
		Check(nm && nm->PdfReachMarginal(
			eContinuationLobeDiffuse,direction)>0.0,
			"NM positive response below NEARZERO retains march reach support");
		Check(nm && nm->PdfMarchMarginal(
			eContinuationLobeDiffuse,direction)>0.0,
			"NM positive response below NEARZERO retains terminal march support");
		if( pel ) {
			ContinuationSamplePel regular, terminal;
			pel->SampleSubset(eContinuationLobeDiffuse,0.5,Point2(0,0),0,true,regular);
			pel->SampleSubset(eContinuationLobeDiffuse,0.5,Point2(0,0),0,false,terminal);
			Check(regular.rouletteSurvived && terminal.rouletteSurvived &&
				regular.reachPdf>0.0 && terminal.reachPdf>0.0,
				"Pel positive sub-NEARZERO response samples regular and terminal segments");
		}
		if( nm ) {
			ContinuationSampleNM regular, terminal;
			nm->SampleSubset(eContinuationLobeDiffuse,0.5,Point2(0,0),0,true,regular);
			nm->SampleSubset(eContinuationLobeDiffuse,0.5,Point2(0,0),0,false,terminal);
			Check(regular.rouletteSurvived && terminal.rouletteSurvived &&
				regular.reachPdf>0.0 && terminal.reachPdf>0.0,
				"NM positive sub-NEARZERO response samples regular and terminal segments");
		}
		safe_release(pel); safe_release(nm);
	}

	void TestInvalidParametersFailClosed()
	{
		const RayIntersectionGeometric ri = MakeIntersection();
		const ContinuationPathState state = NoRouletteState();
		const Scalar nan = BitsToScalar(0x7FF8000000000000ULL);
		const Scalar inf = BitsToScalar(0x7FF0000000000000ULL);
		Check(CreateLambertianContinuationClosureNM(ri,-0.1,state)==0,
			"negative NM reflectance is rejected");
		Check(CreateLambertianContinuationClosureNM(ri,nan,state)==0,
			"NaN NM reflectance is rejected");
		Check(CreateIsotropicPhongContinuationClosureNM(ri,0.2,0.3,inf,state)==0,
			"infinite Phong exponent is rejected");
		Check(CreateOrenNayarContinuationClosurePel(
			ri,RISEPel(0.5),RISEPel(0.2,-0.1,0.2),state)==0,
			"negative Pel Oren-Nayar roughness is rejected");

		UniformColorPainter* rd = new UniformColorPainter(RISEPel(0.2));
		UniformColorPainter* rs = new UniformColorPainter(RISEPel(0.3));
		rd->addref(); rs->addref();
		const Scalar invalidValues[] = { -1.0, nan, inf };
		const char* labels[] = {
			"negative hidden Pel exponent channel is rejected",
			"NaN hidden Pel exponent channel is rejected",
			"infinite hidden Pel exponent channel is rejected"
		};
		for( unsigned int i=0; i<3; ++i ) {
			TestScalarPainter* exponent = new TestScalarPainter(
				ScalarTriple(9.0,invalidValues[i],9.0),false);
			exponent->addref();
			IsotropicPhongMaterial* material =
				new IsotropicPhongMaterial(*rd,*rs,*exponent);
			material->addref();
			const IORStack ior(1.0);
			const IContinuationClosurePel* pel =
				material->MakeContinuationClosurePel(ri,ior,state);
			Check(pel==0,labels[i]);
			safe_release(pel);
			safe_release(material);
			safe_release(exponent);
		}
		{
			TestScalarPainter* exponent = new TestScalarPainter(
				ScalarTriple(9.0),true);
			exponent->addref();
			IsotropicPhongMaterial* material =
				new IsotropicPhongMaterial(*rd,*rs,*exponent);
			material->addref();
			const IORStack ior(1.0);
			const IContinuationClosurePel* pel =
				material->MakeContinuationClosurePel(ri,ior,state);
			Check(pel==0,
				"Pel Phong rejects a statically per-channel exponent painter even at a uniform point");
			safe_release(pel);
			safe_release(material);
			safe_release(exponent);
		}
		safe_release(rd); safe_release(rs);
	}

	// =========================================================================
	// Phase 1 Production Material Closure Tests
	// =========================================================================

	Scalar SmoothSphereTestFn( const Vector3& w )
	{
		return 0.5 + 0.3 * w.x + 0.2 * w.y * w.y + 0.4 * (w.z + 1.0);
	}

	template<class Closure, class Sample>
	void GateMultiLobeNormalizationAndUnbiasedness(
		const Closure& closure,
		const unsigned int mask,
		const Vector3& fallbackNormal,
		const bool applyRoulette,
		const Scalar normTol,
		const Scalar mcRelTol,
		const char* label )
	{
		const unsigned int zSteps = 120;
		const unsigned int phiSteps = 240;
		const Scalar dOmega = 4.0 * PI / Scalar(zSteps * phiSteps);
		Scalar pdfIntegral = 0.0;
		Scalar quadTarget = 0.0;
		for( unsigned int iz = 0; iz < zSteps; ++iz ) {
			const Scalar z = -1.0 + (Scalar(iz) + 0.5) * (2.0 / Scalar(zSteps));
			const Scalar radius = std::sqrt(r_max(Scalar(0), 1.0 - z * z));
			for( unsigned int ip = 0; ip < phiSteps; ++ip ) {
				const Scalar phi = TWO_PI * (Scalar(ip) + 0.5) / Scalar(phiSteps);
				const Vector3 dir(radius * std::cos(phi), radius * std::sin(phi), z);
				pdfIntegral += closure.PdfMarginal(mask, dir) * dOmega;
				const auto fc = closure.EvaluateCosWeightedSubset(mask, dir, fallbackNormal);
				const Scalar val = [&]() {
					if constexpr ( std::is_same_v<decltype(fc), const RISEPel> || std::is_same_v<decltype(fc), RISEPel> ) {
						return (fc[0] + fc[1] + fc[2]) / 3.0;
					} else {
						return fc;
					}
				}();
				quadTarget += val * SmoothSphereTestFn(dir) * dOmega;
			}
		}

		const unsigned int sampleCount = 80000;
		unsigned int nullCount = 0;
		unsigned int pdfMismatch = 0;
		unsigned int reachMismatch = 0;
		long double mcSum = 0.0;
		RandomNumberGenerator rng(133742);
		for( unsigned int i = 0; i < sampleCount; ++i ) {
			const Scalar xiLobe = rng.CanonicalRandom();
			const Scalar u = rng.CanonicalRandom();
			const Scalar v = rng.CanonicalRandom();
			const Scalar xiRR = rng.CanonicalRandom();
			Sample sample;
			const bool selected = closure.SampleSubset(
				mask, xiLobe, Point2(u, v), xiRR, applyRoulette, sample);
			if( !selected || !sample.horizonPassed ) {
				++nullCount;
				continue;
			}
			const Scalar expectedPdf = closure.PdfMarginal(mask, sample.ray.Dir());
			if( std::fabs(sample.pdf - expectedPdf) > 1e-9 * r_max(Scalar(1), expectedPdf) ) {
				++pdfMismatch;
			}
			const Scalar expectedReach = applyRoulette
				? closure.PdfReachMarginal(mask, sample.ray.Dir())
				: closure.PdfMarchMarginal(mask, sample.ray.Dir());
			if( sample.rouletteSurvived &&
				std::fabs(sample.reachPdf - expectedReach) > 1e-9 * r_max(Scalar(1), expectedReach) ) {
				++reachMismatch;
			}
			if( sample.rouletteSurvived ) {
				const Scalar tVal = [&]() {
					if constexpr ( std::is_same_v<decltype(sample.throughput), RISEPel> ) {
						return (sample.throughput[0] + sample.throughput[1] + sample.throughput[2]) / 3.0;
					} else {
						return sample.throughput;
					}
				}();
				mcSum += static_cast<long double>(tVal) * SmoothSphereTestFn(sample.ray.Dir());
			}
		}
		const Scalar nullMass = Scalar(nullCount) / Scalar(sampleCount);
		const Scalar mcEst = static_cast<Scalar>(mcSum / static_cast<long double>(sampleCount));

		Check(pdfMismatch == 0, (std::string(label) + ": sampled pdf == PdfMarginal").c_str());
		Check(reachMismatch == 0, (std::string(label) + ": sampled reachPdf matches marginal").c_str());
		CheckNear(pdfIntegral + nullMass, 1.0, normTol,
			(std::string(label) + ": int(PdfMarginal) + P_null == 1").c_str());
		const Scalar absTol = r_max(Scalar(1e-4), mcRelTol * std::fabs(quadTarget));
		CheckNear(mcEst, quadTarget, absTol,
			(std::string(label) + ": MC E[throughput*g] == int(f*cos*g)").c_str());
	}

	class DerivedGGXMaterial final : public GGXMaterial
	{
	public:
		DerivedGGXMaterial( const IPainter& d, const IPainter& s,
			const IScalarPainter& ax, const IScalarPainter& ay,
			const IScalarPainter& ior, const IScalarPainter& ext ) :
			GGXMaterial( d, s, ax, ay, ior, ext ) {}
	};

	class DerivedCoatedMaterial final : public CoatedMaterial
	{
	public:
		DerivedCoatedMaterial( const IMaterial& b,
			const IScalarPainter& w, const IScalarPainter& ior,
			const IScalarPainter& r, const IScalarPainter& th,
			const IScalarPainter& ab, const IPainter& tint ) :
			CoatedMaterial( b, w, ior, r, th, ab, tint ) {}
	};

	class DerivedHairMaterial final : public HairMaterial
	{
	public:
		explicit DerivedHairMaterial( const HairPainters& p ) : HairMaterial( p ) {}
	};

	class DerivedDielectricMaterial final : public DielectricMaterial
	{
	public:
		DerivedDielectricMaterial( const IScalarPainter& tau, const IScalarPainter& ri,
			const IScalarPainter& scat, const bool hg ) :
			DielectricMaterial( tau, ri, scat, hg ) {}
	};

	class DerivedRoughDielectricMaterial final : public RoughDielectricMaterial
	{
	public:
		DerivedRoughDielectricMaterial( const IScalarPainter& ior,
			const IScalarPainter& ax, const IScalarPainter& ay ) :
			RoughDielectricMaterial( ior, ax, ay ) {}
	};

	class DerivedMixMaterial final : public MixMaterial
	{
	public:
		DerivedMixMaterial( const IMaterial* const* c, const IScalarPainter* const* w,
			const IRayIntersectionModifier* const* m, unsigned int n, const IScalarPainter* pt ) :
			MixMaterial( c, w, m, n, pt ) {}
	};

	void TestPhase1AllowlistAndRedControls()
	{
		UniformColorPainter* c0 = new UniformColorPainter(RISEPel(0.4, 0.3, 0.2));
		UniformColorPainter* white = new UniformColorPainter(RISEPel(1.0, 1.0, 1.0));
		UniformScalarPainter* s02 = new UniformScalarPainter(0.2);
		UniformScalarPainter* s05 = new UniformScalarPainter(0.5);
		UniformScalarPainter* s15 = new UniformScalarPainter(1.5);
		UniformScalarPainter* s00 = new UniformScalarPainter(0.0);
		UniformScalarPainter* s10 = new UniformScalarPainter(1.0);
		UniformScalarPainter* s90 = new UniformScalarPainter(9.0);
		c0->addref(); white->addref(); s02->addref(); s05->addref();
		s15->addref(); s00->addref(); s10->addref(); s90->addref();

		LambertianMaterial* lamb = new LambertianMaterial(*c0); lamb->addref();
		OrenNayarMaterial* oren = new OrenNayarMaterial(*c0, *s05); oren->addref();
		IsotropicPhongMaterial* phong = new IsotropicPhongMaterial(*c0, *c0, *s90); phong->addref();
		GGXMaterial* ggx = new GGXMaterial(*c0, *white, *s02, *s02, *s15, *s00, eFresnelSchlickF0); ggx->addref();
		CoatedMaterial* coatedOren = new CoatedMaterial(*oren, *s10, *s15, *s02, *s00, *s00, *white); coatedOren->addref();
		CoatedMaterial* coatedGGX = new CoatedMaterial(*ggx, *s10, *s15, *s02, *s00, *s00, *white); coatedGGX->addref();
		HairPainters hp = {};
		hp.color = c0; hp.beta_m = s02; hp.beta_n = s02; hp.alpha = s00; hp.ior = s15;
		HairMaterial* hair = new HairMaterial(hp); hair->addref();
		DielectricMaterial* diel = new DielectricMaterial(*s10, *s15, *s00, false); diel->addref();
		RoughDielectricMaterial* rdiel = new RoughDielectricMaterial(*s15, *s02, *s02); rdiel->addref();
		NullMaterial* nullMat = new NullMaterial(); nullMat->addref();
		LambertianLuminaireMaterial* lumNull = new LambertianLuminaireMaterial(*white, 1.0, *nullMat); lumNull->addref();
		LambertianLuminaireMaterial* lumGGX = new LambertianLuminaireMaterial(*white, 1.0, *ggx); lumGGX->addref();

		const IMaterial* mixChildren[2] = { ggx, oren };
		const IScalarPainter* mixWeights[2] = { s02, s05 };
		const IRayIntersectionModifier* mixMods[2] = { nullptr, nullptr };
		MixMaterial* mixValid = new MixMaterial(mixChildren, mixWeights, mixMods, 2, s02); mixValid->addref();

		ClosureCapableUnsupportedMaterial* unsup = new ClosureCapableUnsupportedMaterial(*lamb); unsup->addref();
		const IMaterial* mixBadChildren[2] = { ggx, unsup };
		MixMaterial* mixInvalid = new MixMaterial(mixBadChildren, mixWeights, mixMods, 2, nullptr); mixInvalid->addref();

		DerivedGGXMaterial* dGGX = new DerivedGGXMaterial(*c0, *white, *s02, *s02, *s15, *s00); dGGX->addref();
		DerivedCoatedMaterial* dCoated = new DerivedCoatedMaterial(*oren, *s10, *s15, *s02, *s00, *s00, *white); dCoated->addref();
		DerivedHairMaterial* dHair = new DerivedHairMaterial(hp); dHair->addref();
		DerivedDielectricMaterial* dDiel = new DerivedDielectricMaterial(*s10, *s15, *s00, false); dDiel->addref();
		DerivedRoughDielectricMaterial* dRDiel = new DerivedRoughDielectricMaterial(*s15, *s02, *s02); dRDiel->addref();
		DerivedMixMaterial* dMix = new DerivedMixMaterial(mixChildren, mixWeights, mixMods, 2, s02); dMix->addref();

		Check(IsExactSupportedContinuationMaterial(ggx), "exact GGXMaterial allowlisted");
		Check(IsExactSupportedContinuationMaterial(coatedOren), "exact CoatedMaterial(OrenNayar) allowlisted");
		Check(IsExactSupportedContinuationMaterial(coatedGGX), "exact CoatedMaterial(GGX) allowlisted");
		Check(IsExactSupportedContinuationMaterial(hair), "exact HairMaterial allowlisted");
		Check(IsExactSupportedContinuationMaterial(diel), "exact DielectricMaterial allowlisted");
		Check(IsExactSupportedContinuationMaterial(rdiel), "exact RoughDielectricMaterial allowlisted");
		Check(IsExactSupportedContinuationMaterial(nullMat), "exact NullMaterial allowlisted");
		Check(IsExactSupportedContinuationMaterial(lumNull), "LambertianLuminaire(NullMaterial) allowlisted");
		Check(IsExactSupportedContinuationMaterial(lumGGX), "LambertianLuminaire(GGXMaterial) allowlisted");
		Check(IsExactSupportedContinuationMaterial(mixValid), "exact MixMaterial(GGX+OrenNayar+passthrough) allowlisted");

		// RED controls
		Check(!IsExactSupportedContinuationMaterial(nullptr), "nullptr rejected");
		Check(!IsExactSupportedContinuationMaterial(unsup), "unsupported wrapper rejected");
		Check(!IsExactSupportedContinuationMaterial(mixInvalid), "MixMaterial with unsupported child rejected");
		Check(!IsExactSupportedContinuationMaterial(dGGX), "derived GGXMaterial rejected");
		Check(!IsExactSupportedContinuationMaterial(dCoated), "derived CoatedMaterial rejected");
		Check(!IsExactSupportedContinuationMaterial(dHair), "derived HairMaterial rejected");
		Check(!IsExactSupportedContinuationMaterial(dDiel), "derived DielectricMaterial rejected");
		Check(!IsExactSupportedContinuationMaterial(dRDiel), "derived RoughDielectricMaterial rejected");
		Check(!IsExactSupportedContinuationMaterial(dMix), "derived MixMaterial rejected");

		// NullMaterial closure checks
		{
			const RayIntersectionGeometric ri = MakeIntersection();
			const IORStack ior(1.0);
			const IContinuationClosurePel* np = nullMat->MakeContinuationClosurePel(ri, ior, NoRouletteState());
			const IContinuationClosureNM* nn = nullMat->MakeContinuationClosureNM(ri, ior, 550.0, NoRouletteState());
			Check(np && nn && np->GetLobeMask() == eContinuationLobeNone && !np->HasContinuousLobes() &&
				nn->GetLobeMask() == eContinuationLobeNone && !nn->HasContinuousLobes(),
				"NullMaterial constructs empty non-competing closure");
			safe_release(np);
			safe_release(nn);
		}

		safe_release(dMix); safe_release(dRDiel); safe_release(dDiel);
		safe_release(dHair); safe_release(dCoated); safe_release(dGGX);
		safe_release(mixInvalid); safe_release(unsup); safe_release(mixValid);
		safe_release(lumGGX); safe_release(lumNull); safe_release(nullMat);
		safe_release(rdiel); safe_release(diel); safe_release(hair);
		safe_release(coatedGGX); safe_release(coatedOren); safe_release(ggx);
		safe_release(phong); safe_release(oren); safe_release(lamb);
		safe_release(s90); safe_release(s10); safe_release(s00); safe_release(s15);
		safe_release(s05); safe_release(s02); safe_release(white); safe_release(c0);
	}

	void TestGGXClosureParityAndNormalization()
	{
		UniformColorPainter* diff = new UniformColorPainter(RISEPel(0.25, 0.18, 0.12));
		UniformColorPainter* spec = new UniformColorPainter(RISEPel(0.75, 0.55, 0.35));
		UniformScalarPainter* ax = new UniformScalarPainter(0.25);
		UniformScalarPainter* ay = new UniformScalarPainter(0.45);
		UniformScalarPainter* ior = new UniformScalarPainter(1.5);
		UniformScalarPainter* ext = new UniformScalarPainter(2.8);
		UniformScalarPainter* filmIor = new UniformScalarPainter(1.38);
		UniformScalarPainter* filmExt = new UniformScalarPainter(0.0);
		UniformScalarPainter* filmTh = new UniformScalarPainter(320.0);
		diff->addref(); spec->addref(); ax->addref(); ay->addref();
		ior->addref(); ext->addref(); filmIor->addref(); filmExt->addref(); filmTh->addref();

		const FresnelMode modes[4] = {
			eFresnelConstant, eFresnelSchlickF0, eFresnelConductor, eFresnelThinFilmConductor
		};
		const char* modeNames[4] = {
			"GGX-Constant", "GGX-SchlickF0", "GGX-Conductor", "GGX-ThinFilm"
		};
		const Vector3 viewDir = Vector3Ops::Normalize(Vector3(0.4, -0.2, -0.89));
		const Vector3 tiltedNormal = Vector3Ops::Normalize(Vector3(0.25, 0.1, 0.96));
		RayIntersectionGeometric ri = MakeIntersection(tiltedNormal, viewDir);
		ri.glossyFilterWidth = 0.05;
		const IORStack iorStack(1.0);
		ContinuationPathState rrState;
		rrState.pathDepth = 4; rrState.rrMinDepth = 2; rrState.rrThreshold = 1.5; rrState.importance = 1.0;

		for( int m = 0; m < 4; ++m ) {
			GGXMaterial* mat = (m == 3)
				? new GGXMaterial(*diff, *spec, *ax, *ay, *ior, *ext, modes[m], nullptr, filmIor, filmExt, filmTh)
				: new GGXMaterial(*diff, *spec, *ax, *ay, *ior, *ext, modes[m]);
			mat->addref();

			const IContinuationClosurePel* pel = mat->MakeContinuationClosurePel(ri, iorStack, rrState);
			const IContinuationClosureNM* nm = mat->MakeContinuationClosureNM(ri, iorStack, 550.0, rrState);
			Check(pel && nm && pel->HasContinuousLobes() && !pel->SupportsPerLobeGuiding(),
				(std::string(modeNames[m]) + " constructs continuous closure").c_str());

			// Pointwise value parity with IBSDF::value / valueNM
			if( pel && nm ) {
				const IBSDF* brdf = mat->GetBSDF();
				const Vector3 dirs[3] = {
					Vector3Ops::Normalize(Vector3(0.1, 0.2, 0.97)),
					Vector3Ops::Normalize(Vector3(-0.5, 0.3, 0.81)),
					Vector3Ops::Normalize(Vector3(0.3, -0.6, 0.74))
				};
				for( int d = 0; d < 3; ++d ) {
					const RISEPel evPel = pel->EvaluateSubset(pel->GetLobeMask(), dirs[d]);
					const RISEPel refPel = brdf->value(dirs[d], ri);
					CheckPelNear(evPel, refPel, 1e-11, (std::string(modeNames[m]) + " Pel value parity").c_str());
					const Scalar evNM = nm->EvaluateSubset(nm->GetLobeMask(), dirs[d]);
					const Scalar refNM = brdf->valueNM(dirs[d], ri, 550.0);
					CheckNear(evNM, refNM, 1e-11, (std::string(modeNames[m]) + " NM value parity").c_str());
				}
				GateMultiLobeNormalizationAndUnbiasedness<IContinuationClosurePel, ContinuationSamplePel>(
					*pel, pel->GetLobeMask(), ri.vNormal, false, 0.015, 0.025,
					(std::string(modeNames[m]) + " Pel noRR").c_str());
				GateMultiLobeNormalizationAndUnbiasedness<IContinuationClosureNM, ContinuationSampleNM>(
					*nm, nm->GetLobeMask(), ri.vNormal, true, 0.015, 0.035,
					(std::string(modeNames[m]) + " NM withRR").c_str());
			}
			safe_release(pel);
			safe_release(nm);
			safe_release(mat);
		}

		// Fail-closed NaN / negative roughness test
		const Scalar nan = BitsToScalar(0x7FF8000000000000ULL);
		UniformScalarPainter* badAx = new UniformScalarPainter(nan); badAx->addref();
		GGXMaterial* badGGX = new GGXMaterial(*diff, *spec, *badAx, *ay, *ior, *ext, eFresnelSchlickF0); badGGX->addref();
		const IContinuationClosureNM* badCl = badGGX->MakeContinuationClosureNM(ri, iorStack, 550.0, NoRouletteState());
		Check(badCl == nullptr, "GGX NaN alphaX fails closed");
		safe_release(badCl); safe_release(badGGX); safe_release(badAx);

		safe_release(filmTh); safe_release(filmExt); safe_release(filmIor);
		safe_release(ext); safe_release(ior); safe_release(ay); safe_release(ax);
		safe_release(spec); safe_release(diff);
	}

	void TestCoatedClosureParityAndNormalization()
	{
		UniformColorPainter* albedo = new UniformColorPainter(RISEPel(0.45, 0.32, 0.22));
		UniformColorPainter* spec = new UniformColorPainter(RISEPel(0.6, 0.5, 0.4));
		UniformColorPainter* black = new UniformColorPainter(RISEPel(0.0, 0.0, 0.0));
		UniformColorPainter* tint = new UniformColorPainter(RISEPel(0.9, 0.85, 0.75));
		UniformScalarPainter* r04 = new UniformScalarPainter(0.4);
		UniformScalarPainter* r015 = new UniformScalarPainter(0.15);
		UniformScalarPainter* w08 = new UniformScalarPainter(0.8);
		UniformScalarPainter* w00 = new UniformScalarPainter(0.0);
		UniformScalarPainter* ior15 = new UniformScalarPainter(1.5);
		UniformScalarPainter* th02 = new UniformScalarPainter(0.2);
		UniformScalarPainter* ab03 = new UniformScalarPainter(0.3);
		UniformScalarPainter* ext00 = new UniformScalarPainter(0.0);
		albedo->addref(); spec->addref(); black->addref(); tint->addref();
		r04->addref(); r015->addref(); w08->addref(); w00->addref();
		ior15->addref(); th02->addref(); ab03->addref(); ext00->addref();

		OrenNayarMaterial* oren = new OrenNayarMaterial(*albedo, *r04); oren->addref();
		GGXMaterial* ggx = new GGXMaterial(*albedo, *spec, *r04, *r04, *ior15, *ext00, eFresnelSchlickF0); ggx->addref();
		GGXMaterial* blackGGX = new GGXMaterial(*black, *black, *r04, *r04, *ior15, *ext00, eFresnelSchlickF0); blackGGX->addref();

		CoatedMaterial* coatedOren = new CoatedMaterial(*oren, *w08, *ior15, *r015, *th02, *ab03, *tint); coatedOren->addref();
		CoatedMaterial* coatedGGX = new CoatedMaterial(*ggx, *w08, *ior15, *r015, *th02, *ab03, *tint); coatedGGX->addref();
		CoatedMaterial* coatedGGXZeroW = new CoatedMaterial(*ggx, *w00, *ior15, *r015, *th02, *ab03, *tint); coatedGGXZeroW->addref();
		CoatedMaterial* coatedBlackGGX = new CoatedMaterial(*blackGGX, *w08, *ior15, *r015, *th02, *ab03, *tint); coatedBlackGGX->addref();

		const Vector3 viewDir = Vector3Ops::Normalize(Vector3(0.55, 0.15, -0.82));
		const Vector3 tiltedNormal = Vector3Ops::Normalize(Vector3(0.3, -0.1, 0.95));
		const RayIntersectionGeometric ri = MakeIntersection(tiltedNormal, viewDir);
		const IORStack iorStack(1.0);
		ContinuationPathState rrState;
		rrState.pathDepth = 4; rrState.rrMinDepth = 2; rrState.rrThreshold = 1.5; rrState.importance = 1.0;

		CoatedMaterial* mats[4] = { coatedOren, coatedGGX, coatedGGXZeroW, coatedBlackGGX };
		const char* names[4] = { "Coated(OrenNayar)", "Coated(GGX)", "Coated(GGX,w=0)", "Coated(BlackGGX)" };
		for( int i = 0; i < 4; ++i ) {
			const IContinuationClosurePel* pel = mats[i]->MakeContinuationClosurePel(ri, iorStack, rrState);
			const IContinuationClosureNM* nm = mats[i]->MakeContinuationClosureNM(ri, iorStack, 550.0, rrState);
			Check(pel && nm && pel->HasContinuousLobes() && !pel->SupportsPerLobeGuiding(),
				(std::string(names[i]) + " constructs closure").c_str());
			if( pel && nm ) {
				const IBSDF* brdf = mats[i]->GetBSDF();
				const Vector3 testDir = Vector3Ops::Normalize(Vector3(-0.3, 0.4, 0.86));
				CheckPelNear(pel->EvaluateSubset(pel->GetLobeMask(), testDir),
					brdf->value(testDir, ri), 1e-11, (std::string(names[i]) + " Pel value parity").c_str());
				CheckNear(nm->EvaluateSubset(nm->GetLobeMask(), testDir),
					brdf->valueNM(testDir, ri, 550.0), 1e-11, (std::string(names[i]) + " NM value parity").c_str());

				GateMultiLobeNormalizationAndUnbiasedness<IContinuationClosurePel, ContinuationSamplePel>(
					*pel, pel->GetLobeMask(), ri.vNormal, false, 0.02, 0.03,
					(std::string(names[i]) + " Pel noRR").c_str());
				GateMultiLobeNormalizationAndUnbiasedness<IContinuationClosureNM, ContinuationSampleNM>(
					*nm, nm->GetLobeMask(), ri.vNormal, true, 0.02, 0.04,
					(std::string(names[i]) + " NM withRR").c_str());
			}
			safe_release(pel);
			safe_release(nm);
		}

		// Fail-closed negative coat weight
		UniformScalarPainter* negW = new UniformScalarPainter(-0.1); negW->addref();
		CoatedMaterial* badCoat = new CoatedMaterial(*oren, *negW, *ior15, *r015, *th02, *ab03, *tint); badCoat->addref();
		const IContinuationClosureNM* badCl = badCoat->MakeContinuationClosureNM(ri, iorStack, 550.0, NoRouletteState());
		Check(badCl == nullptr, "Coated negative weight fails closed");
		safe_release(badCl); safe_release(badCoat); safe_release(negW);

		safe_release(coatedBlackGGX); safe_release(coatedGGXZeroW);
		safe_release(coatedGGX); safe_release(coatedOren);
		safe_release(blackGGX); safe_release(ggx); safe_release(oren);
		safe_release(ext00); safe_release(ab03); safe_release(th02); safe_release(ior15);
		safe_release(w00); safe_release(w08); safe_release(r015); safe_release(r04);
		safe_release(tint); safe_release(black); safe_release(spec); safe_release(albedo);
	}

	void TestHairClosureParityAndNormalization()
	{
		UniformColorPainter* color = new UniformColorPainter(RISEPel(0.28, 0.35, 0.16));
		UniformScalarPainter* betaM = new UniformScalarPainter(0.32);
		UniformScalarPainter* betaN = new UniformScalarPainter(0.45);
		UniformScalarPainter* alpha = new UniformScalarPainter(2.5);
		UniformScalarPainter* ior = new UniformScalarPainter(1.55);
		UniformScalarPainter* medRatio = new UniformScalarPainter(0.45);
		UniformScalarPainter* medScat = new UniformScalarPainter(3.5);
		UniformScalarPainter* medG = new UniformScalarPainter(0.3);
		color->addref(); betaM->addref(); betaN->addref(); alpha->addref();
		ior->addref(); medRatio->addref(); medScat->addref(); medG->addref();

		HairPainters hpBase = {};
		hpBase.color = color; hpBase.beta_m = betaM; hpBase.beta_n = betaN; hpBase.alpha = alpha; hpBase.ior = ior;
		HairMaterial* hairBase = new HairMaterial(hpBase); hairBase->addref();

		HairPainters hpMed = hpBase;
		hpMed.medulla_ratio = medRatio; hpMed.medulla_scatter = medScat; hpMed.medulla_g = medG;
		HairMaterial* hairMed = new HairMaterial(hpMed); hairMed->addref();

		const Vector3 viewDir = Vector3Ops::Normalize(Vector3(0.3, 0.5, -0.81));
		RayIntersectionGeometric ri = MakeIntersection(Vector3(0, 0, 1), viewDir);
		ri.ptCoord = Point2(0.35, 0.25); // non-center h offset on fiber
		const IORStack iorStack(1.0);
		ContinuationPathState rrState;
		rrState.pathDepth = 4; rrState.rrMinDepth = 2; rrState.rrThreshold = 1.5; rrState.importance = 1.0;

		HairMaterial* mats[2] = { hairBase, hairMed };
		const char* names[2] = { "Hair(Chiang)", "Hair(YanMedulla)" };
		for( int i = 0; i < 2; ++i ) {
			const IContinuationClosurePel* pel = mats[i]->MakeContinuationClosurePel(ri, iorStack, rrState);
			const IContinuationClosureNM* nm = mats[i]->MakeContinuationClosureNM(ri, iorStack, 550.0, rrState);
			Check(pel && nm && pel->HasContinuousLobes() && !pel->SupportsPerLobeGuiding(),
				(std::string(names[i]) + " constructs closure").c_str());
			if( pel && nm ) {
				const IBSDF* brdf = mats[i]->GetBSDF();
				// Check both reflection AND far-side transmission AND equatorial (n.wo == 0)!
				const Vector3 dirs[3] = {
					Vector3Ops::Normalize(Vector3(0.2, -0.3, 0.93)),
					Vector3Ops::Normalize(Vector3(-0.4, 0.2, -0.89)),
					Vector3Ops::Normalize(Vector3(0.8, 0.6, 0.0)) // equator: dot(n, wo) == 0!
				};
				for( int d = 0; d < 3; ++d ) {
					const RISEPel evPel = pel->EvaluateSubset(pel->GetLobeMask(), dirs[d]);
					const RISEPel refPel = brdf->value(dirs[d], ri);
					CheckPelNear(evPel, refPel, 1e-10, (std::string(names[i]) + " Pel value parity").c_str());
					const Scalar absCos = std::fabs(Vector3Ops::Dot(dirs[d], ri.vNormal));
					const RISEPel cwPel = pel->EvaluateCosWeightedSubset(pel->GetLobeMask(), dirs[d], ri.vNormal);
					const Scalar evNM = nm->EvaluateSubset(nm->GetLobeMask(), dirs[d]);
					const Scalar refNM = brdf->valueNM(dirs[d], ri, 550.0);
					CheckNear(evNM, refNM, 1e-10, (std::string(names[i]) + " NM value parity").c_str());
					const Scalar cwNM = nm->EvaluateCosWeightedSubset(nm->GetLobeMask(), dirs[d], ri.vNormal);
					if( absCos > 1e-3 ) {
						// Off-equator: HairBRDF::value returns fsum / |n.wo|, so EvaluateCosWeightedSubset == EvaluateSubset * |n.wo|
						CheckPelNear(cwPel, evPel * absCos, 1e-12, (std::string(names[i]) + " Pel EvaluateCosWeightedSubset == fsum").c_str());
						CheckNear(cwNM, evNM * absCos, 1e-12, (std::string(names[i]) + " NM EvaluateCosWeightedSubset == fsum").c_str());
					} else {
						// [P0 #10] Equator (|n.wo| == 0): EvaluateCosWeightedSubset returns exact positive fsum without 0/0 drop!
						Check(cwPel[0] > 0.0 && cwPel[1] > 0.0 && cwPel[2] > 0.0 && cwNM > 0.0,
							(std::string(names[i]) + " equator EvaluateCosWeightedSubset remains positive").c_str());
					}
				}
				GateMultiLobeNormalizationAndUnbiasedness<IContinuationClosurePel, ContinuationSamplePel>(
					*pel, pel->GetLobeMask(), ri.vNormal, false, 0.025, 0.035,
					(std::string(names[i]) + " Pel noRR").c_str());
				GateMultiLobeNormalizationAndUnbiasedness<IContinuationClosureNM, ContinuationSampleNM>(
					*nm, nm->GetLobeMask(), ri.vNormal, true, 0.025, 0.045,
					(std::string(names[i]) + " NM withRR").c_str());
			}
			safe_release(pel);
			safe_release(nm);
		}

		// Fail-closed invalid IOR <= 1.0
		UniformScalarPainter* badIor = new UniformScalarPainter(0.9); badIor->addref();
		HairPainters hpBad = hpBase; hpBad.ior = badIor;
		HairMaterial* badHair = new HairMaterial(hpBad); badHair->addref();
		const IContinuationClosureNM* badCl = badHair->MakeContinuationClosureNM(ri, iorStack, 550.0, NoRouletteState());
		Check(badCl == nullptr, "Hair IOR <= 1 fails closed");
		safe_release(badCl); safe_release(badHair); safe_release(badIor);

		safe_release(hairMed); safe_release(hairBase);
		safe_release(medG); safe_release(medScat); safe_release(medRatio);
		safe_release(ior); safe_release(alpha); safe_release(betaN); safe_release(betaM);
		safe_release(color);
	}

	void TestDielectricClosurePureDeltaAndIORStack()
	{
		UniformScalarPainter* tau = new UniformScalarPainter(0.95);
		UniformScalarPainter* ior = new UniformScalarPainter(1.5);
		UniformScalarPainter* scatSharp = new UniformScalarPainter(1000000.0);
		UniformScalarPainter* scatZero = new UniformScalarPainter(0.0);
		UniformScalarPainter* scatHG = new UniformScalarPainter(0.5);
		UniformScalarPainter* scatBadHG = new UniformScalarPainter(1.5);
		tau->addref(); ior->addref(); scatSharp->addref(); scatZero->addref(); scatHG->addref(); scatBadHG->addref();

		DielectricMaterial* diel = new DielectricMaterial(*tau, *ior, *scatSharp, false); diel->addref();
		DielectricMaterial* dielHGZero = new DielectricMaterial(*tau, *ior, *scatZero, true); dielHGZero->addref();
		DielectricMaterial* dielHGValid = new DielectricMaterial(*tau, *ior, *scatHG, true); dielHGValid->addref();
		DielectricMaterial* dielHGBad = new DielectricMaterial(*tau, *ior, *scatBadHG, true); dielHGBad->addref();

		const Vector3 viewDir = Vector3Ops::Normalize(Vector3(0.4, 0.0, -0.9165));
		const RayIntersectionGeometric ri = MakeIntersection(Vector3(0, 0, 1), viewDir);
		IORStack iorStack(1.0);
		iorStack.SetCurrentObject(reinterpret_cast<const IObject*>(0x1000));

		const IContinuationClosurePel* pel = diel->MakeContinuationClosurePel(ri, iorStack, NoRouletteState());
		const IContinuationClosureNM* nm = diel->MakeContinuationClosureNM(ri, iorStack, 550.0, NoRouletteState());
		Check(pel && nm && !pel->HasContinuousLobes() && !nm->HasContinuousLobes() &&
			!pel->SupportsPerLobeGuiding() && !nm->SupportsPerLobeGuiding(),
			"Dielectric constructs pure-delta non-competing closure");

		if( nm ) {
			Check(nm->EvaluateSubset(nm->GetLobeMask(), Vector3(0, 0, 1)) == 0.0 &&
				nm->PdfMarginal(nm->GetLobeMask(), Vector3(0, 0, 1)) == 0.0,
				"Dielectric closure reports zero continuous BSDF/PDF");
			// Verify expected throughput matches Fresnel R + tau*T*(eta_i/eta_t)^2
			const unsigned int N = 20000;
			long double sumRefl = 0.0, sumTrans = 0.0;
			unsigned int transCount = 0;
			unsigned int badSamples = 0;
			RandomNumberGenerator rng(9911);
			for( unsigned int i = 0; i < N; ++i ) {
				ContinuationSampleNM s;
				const bool ok = nm->SampleSubset(
					nm->GetLobeMask(), rng.CanonicalRandom(), Point2(0.5, 0.5), 0.0, false, s);
				if( !ok || !s.singular || !s.horizonPassed || !s.rouletteSurvived ) {
					++badSamples;
					continue;
				}
				if( s.type == ScatteredRay::eRayReflection ) {
					sumRefl += s.throughput;
					if( s.hasIORStackTransition ) ++badSamples;
				} else if( s.type == ScatteredRay::eRayRefraction ) {
					sumTrans += s.throughput;
					++transCount;
					if( !s.hasIORStackTransition || !s.nextIORStack ||
						std::fabs(s.nextIORStack->top() - 1.5) >= 1e-12 ) ++badSamples;
				}
			}
			Check(badSamples == 0, "Dielectric all samples valid singular with exact IORStack transitions");
			// Compare against DielectricSPF directly
			ScatteredRayContainer spfRays;
			RandomNumberGenerator spfRng(42);
			IndependentSampler spfSampler(spfRng);
			diel->GetSPF()->ScatterNM(ri, spfSampler, 550.0, spfRays, iorStack);
			Scalar refRefl = 0.0, refTrans = 0.0;
			for( unsigned int k = 0; k < spfRays.Count(); ++k ) {
				const ScatteredRay& sr = spfRays[k];
				if( sr.type == ScatteredRay::eRayReflection ) refRefl += sr.krayNM;
				else if( sr.type == ScatteredRay::eRayRefraction ) {
					const Scalar etaScale = sr.ior_stack
						? (iorStack.top() / sr.ior_stack->top()) * (iorStack.top() / sr.ior_stack->top())
						: 1.0;
					refTrans += sr.krayNM * etaScale;
				}
			}
			Check(transCount > 0, "Dielectric samples transmission rays");
			CheckNear(static_cast<Scalar>(sumRefl / N), refRefl, 0.015,
				"Dielectric closure reflection expectation matches SPF");
			CheckNear(static_cast<Scalar>(sumTrans / N), refTrans, 0.015,
				"Dielectric closure transmission expectation matches SPF * eta^2");
		}

		// [P1 #19]: bHG && g == 0 guards against 1/(2g) NaN and stays finite; out-of-range g fails closed
		const IContinuationClosureNM* hgZeroCl = dielHGZero->MakeContinuationClosureNM(ri, iorStack, 550.0, NoRouletteState());
		const IContinuationClosureNM* hgValidCl = dielHGValid->MakeContinuationClosureNM(ri, iorStack, 550.0, NoRouletteState());
		const IContinuationClosureNM* hgBadCl = dielHGBad->MakeContinuationClosureNM(ri, iorStack, 550.0, NoRouletteState());
		Check(hgZeroCl != nullptr && !hgZeroCl->HasContinuousLobes(), "Dielectric bHG g==0 constructs guarded singular closure");
		if( hgZeroCl ) {
			ContinuationSampleNM s;
			Check(hgZeroCl->SampleSubset(eContinuationLobeTransmission, 0.5, Point2(0.3, 0.7), 0.0, false, s) &&
				RISE::IsFiniteDouble(s.ray.Dir().x) && RISE::IsFiniteDouble(s.ray.Dir().y) && RISE::IsFiniteDouble(s.ray.Dir().z),
				"Dielectric bHG g==0 produces finite direction (no 1/(2g) NaN)");
		}
		Check(hgValidCl != nullptr && !hgValidCl->HasContinuousLobes(), "Dielectric bHG g==0.5 constructs singular closure");
		Check(hgBadCl == nullptr, "Dielectric bHG g>1 fails closed");
		safe_release(hgBadCl); safe_release(hgValidCl); safe_release(hgZeroCl);

		safe_release(nm); safe_release(pel);
		safe_release(dielHGBad); safe_release(dielHGValid); safe_release(dielHGZero); safe_release(diel);
		safe_release(scatBadHG); safe_release(scatHG); safe_release(scatZero); safe_release(scatSharp);
		safe_release(ior); safe_release(tau);
	}

	void TestRoughDielectricClosureParityAndNormalization()
	{
		UniformScalarPainter* ior15 = new UniformScalarPainter(1.5);
		UniformScalarPainter* ior10 = new UniformScalarPainter(1.0);
		UniformScalarPainter* ax = new UniformScalarPainter(0.25);
		UniformScalarPainter* ay = new UniformScalarPainter(0.40);
		ior15->addref(); ior10->addref(); ax->addref(); ay->addref();

		RoughDielectricMaterial* rd = new RoughDielectricMaterial(*ior15, *ax, *ay); rd->addref();
		RoughDielectricMaterial* rdEq = new RoughDielectricMaterial(*ior10, *ax, *ay); rdEq->addref();

		const Vector3 viewDir = Vector3Ops::Normalize(Vector3(0.35, -0.2, -0.915));
		const Vector3 tiltedNormal = Vector3Ops::Normalize(Vector3(0.2, 0.1, 0.974));
		const RayIntersectionGeometric ri = MakeIntersection(tiltedNormal, viewDir);
		IORStack iorStack(1.0);
		iorStack.SetCurrentObject(reinterpret_cast<const IObject*>(0x1000));
		ContinuationPathState rrState;
		rrState.pathDepth = 4; rrState.rrMinDepth = 2; rrState.rrThreshold = 1.5; rrState.importance = 1.0;

		const IContinuationClosurePel* pel = rd->MakeContinuationClosurePel(ri, iorStack, rrState);
		const IContinuationClosureNM* nm = rd->MakeContinuationClosureNM(ri, iorStack, 550.0, rrState);
		Check(pel && nm && pel->HasContinuousLobes() && !pel->SupportsPerLobeGuiding(),
			"RoughDielectric(eta!=1) constructs continuous closure");
		if( pel && nm ) {
			const IBSDF* brdf = rd->GetBSDF();
			const Vector3 reflDir = Vector3Ops::Normalize(Vector3(-0.3, 0.2, 0.93));
			const Vector3 transDir = Vector3Ops::Normalize(Vector3(0.25, -0.15, -0.956));
			CheckPelNear(pel->EvaluateSubset(pel->GetLobeMask(), reflDir),
				brdf->valueStateful(reflDir, ri, &iorStack), 1e-11,
				"RoughDielectric Pel reflection value parity");
			CheckPelNear(pel->EvaluateSubset(pel->GetLobeMask(), transDir),
				brdf->valueStateful(transDir, ri, &iorStack), 1e-11,
				"RoughDielectric Pel transmission value parity");
			CheckNear(nm->EvaluateSubset(nm->GetLobeMask(), transDir),
				brdf->valueStatefulNM(transDir, ri, 550.0, &iorStack), 1e-11,
				"RoughDielectric NM transmission value parity");

			// ResolveOutgoingIORStack checks
			IORStack outStack(1.0);
			Check(!nm->ResolveOutgoingIORStack(reflDir, outStack),
				"RoughDielectric reflection does not transition IOR stack");
			Check(nm->ResolveOutgoingIORStack(transDir, outStack) &&
				std::fabs(outStack.top() - 1.5) < 1e-12,
				"RoughDielectric transmission transitions IOR stack to 1.5");

			// Full-sphere normalization & unbiasedness (full mask AND glossy-only capped mask!)
			GateMultiLobeNormalizationAndUnbiasedness<IContinuationClosurePel, ContinuationSamplePel>(
				*pel, pel->GetLobeMask(), ri.vNormal, false, 0.02, 0.03,
				"RoughDielectric Pel full-mask noRR");
			GateMultiLobeNormalizationAndUnbiasedness<IContinuationClosureNM, ContinuationSampleNM>(
				*nm, nm->GetLobeMask(), ri.vNormal, true, 0.02, 0.04,
				"RoughDielectric NM full-mask withRR");
			GateMultiLobeNormalizationAndUnbiasedness<IContinuationClosureNM, ContinuationSampleNM>(
				*nm, eContinuationLobeGlossy, ri.vNormal, false, 0.02, 0.03,
				"RoughDielectric NM glossy-only cap sub-density");
		}
		safe_release(nm); safe_release(pel);

		// eta == 1 pure-delta straight-through check
		const IContinuationClosureNM* eqNM = rdEq->MakeContinuationClosureNM(ri, iorStack, 550.0, NoRouletteState());
		Check(eqNM && !eqNM->HasContinuousLobes(), "RoughDielectric(eta==1) is pure delta");
		if( eqNM ) {
			ContinuationSampleNM s;
			Check(eqNM->SampleSubset(eqNM->GetLobeMask(), 0.5, Point2(0.5, 0.5), 0.0, false, s) &&
				s.singular && s.horizonPassed && s.rouletteSurvived &&
				Vector3Ops::Dot(s.ray.Dir(), viewDir) > 1.0 - 1e-12,
				"RoughDielectric(eta==1) transmits straight through");
		}
		safe_release(eqNM);

		safe_release(rdEq); safe_release(rd);
		safe_release(ay); safe_release(ax); safe_release(ior10); safe_release(ior15);
	}

	void TestMixClosureParityAndNormalization()
	{
		UniformColorPainter* diff = new UniformColorPainter(RISEPel(0.35, 0.25, 0.15));
		UniformColorPainter* spec = new UniformColorPainter(RISEPel(0.65, 0.65, 0.65));
		UniformScalarPainter* ax = new UniformScalarPainter(0.3);
		UniformScalarPainter* ior15 = new UniformScalarPainter(1.5);
		UniformScalarPainter* ext0 = new UniformScalarPainter(0.0);
		UniformScalarPainter* w028 = new UniformScalarPainter(0.28);
		UniformScalarPainter* w040 = new UniformScalarPainter(0.40);
		UniformScalarPainter* w035 = new UniformScalarPainter(0.35);
		UniformScalarPainter* w072 = new UniformScalarPainter(0.72);
		diff->addref(); spec->addref(); ax->addref(); ior15->addref(); ext0->addref();
		w028->addref(); w040->addref(); w035->addref(); w072->addref();

		GGXMaterial* ggx = new GGXMaterial(*diff, *spec, *ax, *ax, *ior15, *ext0, eFresnelSchlickF0); ggx->addref();
		OrenNayarMaterial* oren = new OrenNayarMaterial(*diff, *ax); oren->addref();
		RoughDielectricMaterial* rd = new RoughDielectricMaterial(*ior15, *ax, *ax); rd->addref();

		// Mix 1: GGX (0.28) + passthrough (0.72) -- campfire mat_rain pattern!
		const IMaterial* c1[1] = { ggx };
		const IScalarPainter* w1[1] = { w028 };
		const IRayIntersectionModifier* m1[1] = { nullptr };
		MixMaterial* mixRain = new MixMaterial(c1, w1, m1, 1, w072); mixRain->addref();

		// Mix 2: OrenNayar (0.40) + GGX (0.35) + shortfall absorber (0.25)
		const IMaterial* c2[2] = { oren, ggx };
		const IScalarPainter* w2[2] = { w040, w035 };
		const IRayIntersectionModifier* m2[2] = { nullptr, nullptr };
		MixMaterial* mixTwo = new MixMaterial(c2, w2, m2, 2, nullptr); mixTwo->addref();

		// RED control [P0 #2]: Mix containing interior-containment RoughDielectric fails closed
		const IMaterial* cForbidden[2] = { oren, rd };
		MixMaterial* mixForbidden = new MixMaterial(cForbidden, w2, m2, 2, nullptr); mixForbidden->addref();
		Check(!IsExactSupportedContinuationMaterial(mixForbidden),
			"Mix containing TracksInteriorContainment RoughDielectric rejected by allowlist");

		const Vector3 viewDir = Vector3Ops::Normalize(Vector3(0.3, 0.2, -0.93));
		const RayIntersectionGeometric ri = MakeIntersection(Vector3(0, 0, 1), viewDir);
		IORStack iorStack(1.0);
		iorStack.SetCurrentObject(reinterpret_cast<const IObject*>(0x1000));
		ContinuationPathState rrState;
		rrState.pathDepth = 4; rrState.rrMinDepth = 2; rrState.rrThreshold = 1.5; rrState.importance = 1.0;

		{
			const IContinuationClosureNM* forbiddenCl =
				mixForbidden->MakeContinuationClosureNM(ri, iorStack, 550.0, NoRouletteState());
			Check(forbiddenCl == nullptr, "Mix containing RoughDielectric MakeContinuationClosureNM fails closed");
			safe_release(forbiddenCl);
		}
		safe_release(mixForbidden);

		const IContinuationClosurePel* rainPel = mixRain->MakeContinuationClosurePel(ri, iorStack, rrState);
		const IContinuationClosureNM* rainNM = mixRain->MakeContinuationClosureNM(ri, iorStack, 550.0, rrState);
		Check(rainPel && rainNM && rainPel->HasContinuousLobes(), "Mix(GGX+passthrough) constructs closure");
		if( rainPel && rainNM ) {
			// [P1 #4]: Verify Mix(GGX) BasePdf(lobe, dir) matches child's normalized PdfMarginal(lobe, dir)
			const IContinuationClosureNM* ggxRef = ggx->MakeContinuationClosureNM(ri, iorStack, 550.0, rrState);
			Check(ggxRef != nullptr, "reference GGX NM closure constructs");
			if( ggxRef ) {
				const Vector3 dirs[3] = {
					Vector3Ops::Normalize(Vector3(0.1, 0.2, 0.97)),
					Vector3Ops::Normalize(Vector3(-0.4, 0.3, 0.86)),
					Vector3Ops::Normalize(Vector3(0.5, -0.5, 0.707))
				};
				for( int d = 0; d < 3; ++d ) {
					CheckNear(rainNM->BasePdf(eContinuationLobeDiffuse, dirs[d]),
						ggxRef->PdfMarginal(eContinuationLobeDiffuse, dirs[d]), 1e-12,
						"Mix(GGX) BasePdf(Diffuse) matches GGX normalized diffuse PDF");
					CheckNear(rainNM->BasePdf(eContinuationLobeGlossy, dirs[d]),
						ggxRef->PdfMarginal(eContinuationLobeGlossy, dirs[d]), 1e-12,
						"Mix(GGX) BasePdf(Glossy) matches GGX normalized glossy PDF");
				}
			}
			safe_release(ggxRef);

			GateMultiLobeNormalizationAndUnbiasedness<IContinuationClosurePel, ContinuationSamplePel>(
				*rainPel, rainPel->GetLobeMask(), ri.vNormal, false, 0.02, 0.03,
				"Mix(GGX+passthrough) Pel noRR");
			GateMultiLobeNormalizationAndUnbiasedness<IContinuationClosureNM, ContinuationSampleNM>(
				*rainNM, rainNM->GetLobeMask(), ri.vNormal, true, 0.02, 0.04,
				"Mix(GGX+passthrough) NM withRR");
		}
		safe_release(rainNM); safe_release(rainPel);

		const IContinuationClosurePel* twoPel = mixTwo->MakeContinuationClosurePel(ri, iorStack, rrState);
		const IContinuationClosureNM* twoNM = mixTwo->MakeContinuationClosureNM(ri, iorStack, 550.0, rrState);
		Check(twoPel && twoNM && twoPel->HasContinuousLobes(), "Mix(OrenNayar+GGX+absorber) constructs closure");
		if( twoPel && twoNM ) {
			GateMultiLobeNormalizationAndUnbiasedness<IContinuationClosurePel, ContinuationSamplePel>(
				*twoPel, twoPel->GetLobeMask(), ri.vNormal, false, 0.02, 0.03,
				"Mix(OrenNayar+GGX) Pel noRR");
			GateMultiLobeNormalizationAndUnbiasedness<IContinuationClosureNM, ContinuationSampleNM>(
				*twoNM, twoNM->GetLobeMask(), ri.vNormal, true, 0.02, 0.04,
				"Mix(OrenNayar+GGX) NM withRR");
		}
		safe_release(twoNM); safe_release(twoPel);

		// Fail-closed invalid negative weight
		UniformScalarPainter* negW = new UniformScalarPainter(-0.2); negW->addref();
		const IScalarPainter* wBad[1] = { negW };
		MixMaterial* mixBad = new MixMaterial(c1, wBad, m1, 1, nullptr); mixBad->addref();
		const IContinuationClosureNM* badCl = mixBad->MakeContinuationClosureNM(ri, iorStack, 550.0, NoRouletteState());
		Check(badCl == nullptr, "Mix negative weight fails closed");
		safe_release(badCl); safe_release(mixBad); safe_release(negW);

		safe_release(mixTwo); safe_release(mixRain);
		safe_release(rd); safe_release(oren); safe_release(ggx);
		safe_release(w072); safe_release(w035); safe_release(w040); safe_release(w028);
		safe_release(ext0); safe_release(ior15); safe_release(ax); safe_release(spec); safe_release(diff);
	}
}

int main()
{
	std::cout << "Continuation Closure Phase-B Gate 3" << std::endl;
	TestR42AvailabilityReductionAndCaps();
	TestExtractedRouletteProbabilityMatchesDecision();
	TestIsotropicPhongMixedSplitPelAndNM();
	TestHorizonNormalizationPelAndNM();
	TestHorizonNullAndRouletteMass();
	TestSingleDiffuseMassAndBRDFGrazingPredicates();
	TestMaterialResponseAndMixedSamplingIdentity();
	TestLuminaireAndClayClosureIdentity();
	TestPhongTiltedNormalSamplingIdentity();
	TestDeterministicZeroContinuationGate();
	TestInvalidParametersFailClosed();
	TestPhase1AllowlistAndRedControls();
	TestGGXClosureParityAndNormalization();
	TestCoatedClosureParityAndNormalization();
	TestHairClosureParityAndNormalization();
	TestDielectricClosurePureDeltaAndIORStack();
	TestRoughDielectricClosureParityAndNormalization();
	TestMixClosureParityAndNormalization();
	std::cout << "Passed: " << passed << " Failed: " << failed << std::endl;
	return failed==0 ? 0 : 1;
}
