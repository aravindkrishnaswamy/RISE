//////////////////////////////////////////////////////////////////////
//
//  BlenderBridgePbrMaterialsTest.cpp - ABI v24 contract test for
//    RISE_BLENDER_MATERIAL_ROUGH_DIELECTRIC (6),
//    RISE_BLENDER_MATERIAL_DIFFUSE_TRANSMISSION (7), and
//    RISE_BLENDER_MATERIAL_OREN_NAYAR_EON (8).
//
//  Tabs: 4
//
//////////////////////////////////////////////////////////////////////

#include <cmath>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#include "../src/Blender/native/rise_blender_bridge.cpp"

#include "../src/Library/Interfaces/IMaterialManager.h"
#include "../src/Library/Materials/RoughDielectricMaterial.h"
#include "../src/Library/Materials/DiffuseTransmissionMaterial.h"
#include "../src/Library/Materials/OrenNayarMaterial.h"

static int g_checks   = 0;
static int g_failures = 0;

static void Check( const bool ok, const std::string& what )
{
	++g_checks;
	if( !ok ) {
		++g_failures;
		std::cout << "  FAIL: " << what << std::endl;
	}
}

namespace {

class JobHolder
{
public:
	JobHolder() : p( 0 ) { RISE::RISE_CreateJobPriv( &p ); }
	~JobHolder() { RISE::safe_release( p ); }
	RISE::IJobPriv& operator*() const { return *p; }
	bool Valid() const { return p != 0; }
private:
	JobHolder( const JobHolder& );
	JobHolder& operator=( const JobHolder& );
	RISE::IJobPriv* p;
};

void InitUniformPainter( rise_blender_painter& p, const char* name, float r, float g, float b )
{
	std::memset( &p, 0, sizeof( p ) );
	p.name = name;
	p.kind = RISE_BLENDER_PAINTER_UNIFORM;
	p.color[0] = r;
	p.color[1] = g;
	p.color[2] = b;
}

} // namespace

int main()
{
	std::cout << "=== BlenderBridgePbrMaterialsTest (ABI v24) ===" << std::endl;

	Check( RISE_BLENDER_API_VERSION == 28, "RISE_BLENDER_API_VERSION is 28" );
	Check( rise_blender_api_version() == 28, "rise_blender_api_version() == 28" );

	// 1. RISE_BLENDER_MATERIAL_ROUGH_DIELECTRIC: constant alpha, painter roughness,
	//    dispersion Cauchy IOR, and invalid-slot refusal.
	{
		JobHolder job;
		Check( job.Valid(), "Job created for rough dielectric tests" );

		char err[256] = { 0 };
		rise_blender_painter roughPnt;
		InitUniformPainter( roughPnt, "rd_rough_pnt", 0.5f, 0.5f, 0.5f );
		Check( add_painter( *job, roughPnt, err, sizeof( err ) ), "add rd_rough_pnt" );

		// 1a. Inline GGX alpha + dispersion
		rise_blender_material matConst;
		std::memset( &matConst, 0, sizeof( matConst ) );
		matConst.name = "rd_const_disp";
		matConst.model = RISE_BLENDER_MATERIAL_ROUGH_DIELECTRIC;
		matConst.ior_painter_name = "1.52";
		matConst.alpha_x_painter_name = "0.16";
		matConst.alpha_y_painter_name = "0.16";
		matConst.dispersion_abbe = 55.0;
		Check( add_material( *job, matConst, err, sizeof( err ) ),
			std::string( "add rough dielectric const+dispersion: " ) + err );

		RISE::IMaterial* mConst = ( *job ).GetMaterials()->GetItem( "rd_const_disp" );
		Check( mConst != 0, "rd_const_disp registered" );
		Check( dynamic_cast<RISE::Implementation::RoughDielectricMaterial*>( mConst ) != 0,
			"rd_const_disp is RoughDielectricMaterial" );

		// 1b. Painter-driven perceptual roughness (0.5 -> (0.01 + 0.99*0.5)^2 ~ 0.255)
		rise_blender_material matPnt;
		std::memset( &matPnt, 0, sizeof( matPnt ) );
		matPnt.name = "rd_painter_rough";
		matPnt.model = RISE_BLENDER_MATERIAL_ROUGH_DIELECTRIC;
		matPnt.ior_painter_name = "1.45";
		matPnt.alpha_x_painter_name = "rd_rough_pnt";
		matPnt.alpha_y_painter_name = "rd_rough_pnt";
		Check( add_material( *job, matPnt, err, sizeof( err ) ),
			std::string( "add rough dielectric painter roughness: " ) + err );

		RISE::IMaterial* mPnt = ( *job ).GetMaterials()->GetItem( "rd_painter_rough" );
		Check( dynamic_cast<RISE::Implementation::RoughDielectricMaterial*>( mPnt ) != 0,
			"rd_painter_rough is RoughDielectricMaterial" );

		// 1c. Invalid alpha slot refused & non-positive IOR refused
		rise_blender_material matBad;
		std::memset( &matBad, 0, sizeof( matBad ) );
		matBad.name = "rd_bad";
		matBad.model = RISE_BLENDER_MATERIAL_ROUGH_DIELECTRIC;
		matBad.ior_painter_name = "1.5";
		matBad.alpha_x_painter_name = "nonexistent_painter";
		matBad.alpha_y_painter_name = "0.2";
		err[0] = '\0';
		Check( !add_material( *job, matBad, err, sizeof( err ) ),
			"rough dielectric rejects unknown alpha painter" );
		Check( err[0] != '\0', "rough dielectric error message populated" );

		rise_blender_material matBadIor;
		std::memset( &matBadIor, 0, sizeof( matBadIor ) );
		matBadIor.name = "rd_bad_ior";
		matBadIor.model = RISE_BLENDER_MATERIAL_ROUGH_DIELECTRIC;
		matBadIor.ior_painter_name = "-1.5";
		matBadIor.alpha_x_painter_name = "0.2";
		matBadIor.alpha_y_painter_name = "0.2";
		err[0] = '\0';
		Check( !add_material( *job, matBadIor, err, sizeof( err ) ),
			"rough dielectric rejects non-positive IOR literal" );

		// 1d. Out-of-range painter roughness (>1 and <0) clamps strictly into [1e-4, 1.0]
		rise_blender_painter highPnt, negPnt;
		InitUniformPainter( highPnt, "rd_high_pnt", 5.0f, 5.0f, 5.0f );
		InitUniformPainter( negPnt, "rd_neg_pnt", -2.0f, -2.0f, -2.0f );
		Check( add_painter( *job, highPnt, err, sizeof( err ) ), "add rd_high_pnt" );
		Check( add_painter( *job, negPnt, err, sizeof( err ) ), "add rd_neg_pnt" );

		rise_blender_material matClamp;
		std::memset( &matClamp, 0, sizeof( matClamp ) );
		matClamp.name = "rd_clamped";
		matClamp.model = RISE_BLENDER_MATERIAL_ROUGH_DIELECTRIC;
		matClamp.ior_painter_name = "1.5";
		matClamp.alpha_x_painter_name = "rd_high_pnt";
		matClamp.alpha_y_painter_name = "rd_neg_pnt";
		Check( add_material( *job, matClamp, err, sizeof( err ) ), "add rd_clamped" );
		auto* mClamp = dynamic_cast<RISE::Implementation::RoughDielectricMaterial*>(
			( *job ).GetMaterials()->GetItem( "rd_clamped" ) );
		Check( mClamp != 0, "rd_clamped is RoughDielectricMaterial" );
		if( mClamp ) {
			RISE::RayIntersectionGeometric ri( RISE::Ray(), RISE::nullRasterizerState );
			const double ax = mClamp->GetAlphaX().GetValuesAt( ri ).v[0];
			const double ay = mClamp->GetAlphaY().GetValuesAt( ri ).v[0];
			Check( ax > 0.0 && ax <= 1.0 && std::fabs( ax - 1.0 ) < 1e-6,
				"high roughness clamps to alpha == 1.0" );
			Check( ay > 0.0 && ay <= 1.0 && std::fabs( ay - 1e-4 ) < 1e-7,
				"negative roughness clamps to alpha == 1e-4" );
		}
	}

	// 2. RISE_BLENDER_MATERIAL_DIFFUSE_TRANSMISSION: standalone & inside mix_material
	{
		JobHolder job;
		Check( job.Valid(), "Job created for diffuse transmission tests" );

		char err[256] = { 0 };
		rise_blender_painter leafCol;
		InitUniformPainter( leafCol, "leaf_col", 0.2f, 0.7f, 0.15f );
		Check( add_painter( *job, leafCol, err, sizeof( err ) ), "add leaf_col" );

		rise_blender_material matTrans;
		std::memset( &matTrans, 0, sizeof( matTrans ) );
		matTrans.name = "leaf_translucent";
		matTrans.model = RISE_BLENDER_MATERIAL_DIFFUSE_TRANSMISSION;
		matTrans.diffuse_painter_name = "none";
		matTrans.tau_painter_name = "leaf_col";
		Check( add_material( *job, matTrans, err, sizeof( err ) ),
			std::string( "add diffuse transmission material: " ) + err );

		RISE::IMaterial* mTrans = ( *job ).GetMaterials()->GetItem( "leaf_translucent" );
		Check( dynamic_cast<RISE::Implementation::DiffuseTransmissionMaterial*>( mTrans ) != 0,
			"leaf_translucent is DiffuseTransmissionMaterial" );

		// Compose Diffuse + Translucent inside RISE_BLENDER_MATERIAL_MIX
		rise_blender_material matDiff;
		std::memset( &matDiff, 0, sizeof( matDiff ) );
		matDiff.name = "leaf_diffuse";
		matDiff.model = RISE_BLENDER_MATERIAL_LAMBERT;
		matDiff.diffuse_painter_name = "leaf_col";
		Check( add_material( *job, matDiff, err, sizeof( err ) ), "add leaf_diffuse" );

		rise_blender_mix_child children[2];
		std::memset( children, 0, sizeof( children ) );
		children[0].material_name = "leaf_diffuse";
		children[0].weight_painter_name = "0.6";
		children[1].material_name = "leaf_translucent";
		children[1].weight_painter_name = "0.4";

		rise_blender_material matMix;
		std::memset( &matMix, 0, sizeof( matMix ) );
		matMix.name = "leaf_mix";
		matMix.model = RISE_BLENDER_MATERIAL_MIX;
		matMix.mix_children = children;
		matMix.num_mix_children = 2;
		Check( add_material( *job, matMix, err, sizeof( err ) ),
			std::string( "add mix(diffuse, diffuse_transmission): " ) + err );
	}

	// 3. RISE_BLENDER_MATERIAL_OREN_NAYAR_EON: constant & painter roughness
	{
		JobHolder job;
		Check( job.Valid(), "Job created for Oren-Nayar EON tests" );

		char err[256] = { 0 };
		rise_blender_painter albedoPnt, roughPnt;
		InitUniformPainter( albedoPnt, "clay_albedo", 0.7f, 0.35f, 0.25f );
		InitUniformPainter( roughPnt, "clay_rough", 0.8f, 0.8f, 0.8f );
		Check( add_painter( *job, albedoPnt, err, sizeof( err ) ), "add clay_albedo" );
		Check( add_painter( *job, roughPnt, err, sizeof( err ) ), "add clay_rough" );

		rise_blender_material matConst;
		std::memset( &matConst, 0, sizeof( matConst ) );
		matConst.name = "clay_eon_const";
		matConst.model = RISE_BLENDER_MATERIAL_OREN_NAYAR_EON;
		matConst.diffuse_painter_name = "clay_albedo";
		matConst.roughness_painter_name = "0.75";
		Check( add_material( *job, matConst, err, sizeof( err ) ),
			std::string( "add Oren-Nayar EON const: " ) + err );
		Check( dynamic_cast<RISE::Implementation::OrenNayarMaterial*>(
			( *job ).GetMaterials()->GetItem( "clay_eon_const" ) ) != 0,
			"clay_eon_const is OrenNayarMaterial" );

		rise_blender_material matPnt;
		std::memset( &matPnt, 0, sizeof( matPnt ) );
		matPnt.name = "clay_eon_pnt";
		matPnt.model = RISE_BLENDER_MATERIAL_OREN_NAYAR_EON;
		matPnt.diffuse_painter_name = "clay_albedo";
		matPnt.roughness_painter_name = "clay_rough";
		Check( add_material( *job, matPnt, err, sizeof( err ) ),
			std::string( "add Oren-Nayar EON painter: " ) + err );
		Check( dynamic_cast<RISE::Implementation::OrenNayarMaterial*>(
			( *job ).GetMaterials()->GetItem( "clay_eon_pnt" ) ) != 0,
			"clay_eon_pnt is OrenNayarMaterial" );
	}

	std::cout << "Checks: " << g_checks << ", Failures: " << g_failures << std::endl;
	return g_failures == 0 ? 0 : 1;
}
