//////////////////////////////////////////////////////////////////////
//
//  RoughDielectricAndThinFilmRenderJourneyTest.cpp (Cross-Journey J2)
//
//  End-to-end render journey covering rough_dielectric_material,
//  ggx_material (fresnel_mode thinfilm), and dielectric_material
//  (ar_layer) through CST parsing -> Job derivation -> PT, BDPT, and
//  VCM across Pel, Spectral NM, and Spectral HWSS, plus nested
//  absorbing participating media.
//
//////////////////////////////////////////////////////////////////////

#include <cmath>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include "../src/Library/RISE_API.h"
#include "../src/Library/Interfaces/IJobPriv.h"
#include "../src/Library/Interfaces/IRasterizer.h"
#include "../src/Library/Interfaces/IRasterizerOutput.h"
#include "../src/Library/Materials/RoughDielectricMaterial.h"
#include "../src/Library/Painters/UniformScalarPainter.h"
#include "../src/Library/Shaders/BDPTVertex.h"
#include "../src/Library/Utilities/PathVertexEval.h"
#include "../src/Library/Utilities/Reference.h"
#include "../src/Library/Utilities/Log/Log.h"
#include "TestTempDir.h"

using namespace RISE;
using namespace RISE::Implementation;

namespace
{
	int g_pass = 0;
	int g_fail = 0;

	void Check( const bool cond, const std::string& label )
	{
		if( cond ) {
			++g_pass;
		} else {
			++g_fail;
			std::cout << "  FAIL: " << label << std::endl;
		}
	}

	class CaptureOutput : public virtual IRasterizerOutput, public virtual Reference
	{
	protected:
		~CaptureOutput() {}
	public:
		std::vector<RISEColor> pixels;
		unsigned int width = 0;
		unsigned int height = 0;

		void OutputIntermediateImage( const IRasterImage&, const Rect* ) override {}
		void OutputImage( const IRasterImage& img, const Rect*, const unsigned int ) override
		{
			width = img.GetWidth();
			height = img.GetHeight();
			pixels.clear();
			pixels.reserve( static_cast<size_t>( width ) * height );
			for( unsigned int y = 0; y < height; ++y ) {
				for( unsigned int x = 0; x < width; ++x ) {
					pixels.push_back( img.GetPEL( x, y ) );
				}
			}
		}
	};

	struct RenderMean
	{
		bool ok = false;
		double r = 0.0, g = 0.0, b = 0.0, lum = 0.0;
	};

	RenderMean RenderScene( const std::string& sceneText, const char* tag )
	{
		RenderMean out;
		const std::string path = RISE::TestSupport::ScratchPath( std::string( "j2_" ) + tag + ".RISEscene" );
		{
			std::ofstream ofs( path.c_str(), std::ios::binary );
			if( !ofs ) return out;
			ofs << sceneText;
		}

		IJobPriv* pJob = nullptr;
		if( !RISE_CreateJobPriv( &pJob ) || !pJob ) {
			std::remove( path.c_str() );
			return out;
		}

		const bool loaded = pJob->LoadAsciiSceneViaCst( path.c_str() );
		std::remove( path.c_str() );
		if( !loaded || !pJob->GetRasterizer() ) {
			safe_release( pJob );
			return out;
		}

		pJob->RemoveRasterizerOutputs();
		CaptureOutput* cap = new CaptureOutput();
		GlobalLog()->PrintNew( cap, __FILE__, __LINE__, "J2 capture" );
		pJob->GetRasterizer()->AddRasterizerOutput( cap );

		const bool rendered = pJob->Rasterize() && !cap->pixels.empty();
		if( rendered ) {
			bool allFinite = true;
			double sr = 0.0, sg = 0.0, sb = 0.0;
			for( const RISEColor& c : cap->pixels ) {
				if( !std::isfinite( c.base.r ) || !std::isfinite( c.base.g ) || !std::isfinite( c.base.b ) ) {
					allFinite = false;
					break;
				}
				sr += c.base.r;
				sg += c.base.g;
				sb += c.base.b;
			}
			const double invN = 1.0 / static_cast<double>( cap->pixels.size() );
			out.r = sr * invN;
			out.g = sg * invN;
			out.b = sb * invN;
			out.lum = ( out.r + out.g + out.b ) / 3.0;
			out.ok = allFinite;
		}

		safe_release( cap );
		safe_release( pJob );
		return out;
	}

	enum class Integrator { PT, BDPT, VCM };
	enum class Domain { Pel, SpectralNM, SpectralHWSS };

	std::string MakeRasterizerChunk( Integrator integ, Domain dom, unsigned int spp, const char* envPainter )
	{
		const char* prefix = ( integ == Integrator::PT ) ? "pathtracing"
			: ( integ == Integrator::BDPT ) ? "bdpt" : "vcm";
		const char* suffix = ( dom == Domain::Pel ) ? "_pel_rasterizer" : "_spectral_rasterizer";
		std::ostringstream os;
		os << prefix << suffix << "\n{\n"
		   << "\tsamples " << spp << "\n"
		   << "\tpixel_filter box\n"
		   << "\toidn_denoise FALSE\n";
		if( integ == Integrator::BDPT || integ == Integrator::VCM ) {
			os << "\tmax_eye_depth 12\n\tmax_light_depth 6\n";
		} else {
			os << "\trr_min_depth 12\n";
		}
		if( dom != Domain::Pel ) {
			os << "\tnum_wavelengths 64\n"
			   << "\thwss " << ( dom == Domain::SpectralHWSS ? "TRUE" : "FALSE" ) << "\n";
		}
		if( envPainter && envPainter[0] ) {
			os << "\tradiance_map " << envPainter << "\n"
			   << "\tradiance_scale 1.0\n"
			   << "\tradiance_background TRUE\n";
		}
		os << "}\n\n";
		return os.str();
	}

	std::string TagOf( Integrator i, Domain d )
	{
		const char* is = ( i == Integrator::PT ) ? "PT" : ( i == Integrator::BDPT ? "BDPT" : "VCM" );
		const char* ds = ( d == Domain::Pel ) ? "Pel" : ( d == Domain::SpectralNM ? "NM" : "HWSS" );
		return std::string( is ) + "_" + ds;
	}

	// -----------------------------------------------------------------
	// 0. Exact unit verification of PathVertexEval::VertexPdfContext::StackFor
	//    across single solid, nested media (enclosingIOR), and double-sided
	//    closed meshes (bOpenSheet=true, bProvablyNoInterior=false).
	// -----------------------------------------------------------------
	void JourneyReversePdfUnitCheck()
	{
		std::cout << "--- Journey 0: PathVertexEval::StackFor exact reverse-PDF checks ---\n";
		UniformScalarPainter* pIor = new UniformScalarPainter( 1.6 );
		UniformScalarPainter* pAx  = new UniformScalarPainter( 0.22 );
		UniformScalarPainter* pAy  = new UniformScalarPainter( 0.22 );
		RoughDielectricMaterial* pMat = new RoughDielectricMaterial( *pIor, *pAx, *pAy );
		const ISPF* pSPF = pMat->GetSPF();

		// Dummy distinct object pointer for IORStack identity
		const int dummyObjTag = 42;
		const IObject* pObj = reinterpret_cast<const IObject*>( &dummyObjTag );

		const Vector3 N( 0, 1, 0 );
		const Vector3 wiOut = Vector3Ops::Normalize( Vector3( 0.35, 0.90, 0.20 ) );   // above surface (exterior)
		const Vector3 wiIn  = Vector3Ops::Normalize( Vector3( -0.25, -0.92, -0.18 ) ); // below surface (interior)

		auto evalDirect = [&]( const Vector3& wi, const Vector3& wo, const IORStack& stack, bool bOpen, bool bNoInt, bool opposes ) {
			RayIntersectionGeometric ri( Ray( Point3( 0, 0, 0 ), -wi ), nullRasterizerState );
			ri.bHit = true;
			ri.ptIntersection = Point3( 0, 0, 0 );
			ri.vNormal = N;
			ri.vGeomNormal = N;
			ri.onb.CreateFromW( N );
			ri.bOpenSheet = bOpen;
			ri.bProvablyNoInterior = bNoInt;
			ri.arrivalGeomFacing = opposes ? -1 : 1;
			return pSPF->Pdf( ri, wo, stack );
		};

		// (a) Single solid in air (entering from air 1.0 -> reverse query arrives from inside glass 1.6)
		{
			BDPTVertex v;
			v.type = BDPTVertex::SURFACE;
			v.position = Point3( 0, 0, 0 );
			v.normal = N;
			v.geomNormal = N;
			v.onb.CreateFromW( N );
			v.pMaterial = pMat;
			v.pObject = pObj;
			v.mediumIOR = 1.0;
			v.enclosingIOR = 1.0;
			v.insideObject = false;
			v.bGeomNormalOpposesArrival = true; // forward ray came from +y (dot(N, -wiOut) < 0)

			IORStack insideStack( 1.0 );
			insideStack.SetCurrentObject( pObj );
			insideStack.push( 1.6 );
			const Scalar pdfExpected = evalDirect( wiIn, wiOut, insideStack, false, false, true );
			const Scalar pdfActual   = PathVertexEval::EvalPdfAtVertex( v, wiIn, wiOut );
			const Scalar pdfNM       = PathVertexEval::EvalPdfAtVertexNM( v, wiIn, wiOut, 550.0 );
			Check( pdfExpected > 0.0 && std::fabs( pdfActual - pdfExpected ) <= 1e-12 * pdfExpected,
				"StackFor single solid (outside->inside reverse PDF) matches exact 1.6->1.0 stack" );
			Check( std::fabs( pdfNM - pdfExpected ) <= 1e-12 * pdfExpected,
				"StackForNM single solid matches exact 1.6->1.0 stack" );
		}

		// (b) Nested glass (1.6) inside water (1.33): vertex arrived from INSIDE glass (insideObject=true,
		//     mediumIOR=1.6, enclosingIOR=1.33). Reverse query arrives from WATER (+y) into glass (-y).
		{
			BDPTVertex v;
			v.type = BDPTVertex::SURFACE;
			v.position = Point3( 0, 0, 0 );
			v.normal = N;
			v.geomNormal = N;
			v.onb.CreateFromW( N );
			v.pMaterial = pMat;
			v.pObject = pObj;
			v.mediumIOR = 1.6;
			v.enclosingIOR = 1.33;
			v.insideObject = true;
			v.bGeomNormalOpposesArrival = false; // forward ray came from -y (dot(N, -wiIn) > 0)

			IORStack waterStack( 1.33 );
			waterStack.SetCurrentObject( pObj );
			IORStack wrongAirStack( 1.0 );
			wrongAirStack.SetCurrentObject( pObj );

			const Scalar pdfWater = evalDirect( wiOut, wiIn, waterStack, false, false, false );
			const Scalar pdfAir   = evalDirect( wiOut, wiIn, wrongAirStack, false, false, false );
			const Scalar pdfActual = PathVertexEval::EvalPdfAtVertex( v, wiOut, wiIn );
			const Scalar pdfNM     = PathVertexEval::EvalPdfAtVertexNM( v, wiOut, wiIn, 550.0 );
			Check( std::fabs( pdfWater - pdfAir ) > 0.05 * pdfWater,
				"Nested media test fixture separates water (1.33) from air (1.0) reverse PDF" );
			Check( std::fabs( pdfActual - pdfWater ) <= 1e-12 * pdfWater,
				"StackFor nested glass-in-water uses enclosingIOR=1.33 (not air 1.0)" );
			Check( std::fabs( pdfNM - pdfWater ) <= 1e-12 * pdfWater,
				"StackForNM nested glass-in-water uses enclosingIOR=1.33" );

			// Also verify forward BuildVertexIORStack preserves enclosingIOR=1.33 on exit!
			IORStack exitStack( 1.33 );
			exitStack.SetCurrentObject( pObj );
			exitStack.push( 1.6 );
			const Scalar pdfFwdExpected = evalDirect( wiIn, wiOut, exitStack, false, false, false );
			const Scalar pdfFwdActual   = PathVertexEval::EvalPdfAtVertex( v, wiIn, wiOut );
			Check( std::fabs( pdfFwdActual - pdfFwdExpected ) <= 1e-12 * pdfFwdExpected,
				"BuildVertexIORStack preserves enclosingIOR=1.33 on nested exit forward PDF" );
		}

		// (c) Double-sided closed mesh (bOpenSheet=true, bProvablyNoInterior=false):
		//     RoughDielectricSurface treats it as a closed solid via stack->containsCurrent(),
		//     so StackFor MUST flip sides for reverse queries.
		{
			BDPTVertex v;
			v.type = BDPTVertex::SURFACE;
			v.position = Point3( 0, 0, 0 );
			v.normal = N;
			v.geomNormal = N;
			v.onb.CreateFromW( N );
			v.pMaterial = pMat;
			v.pObject = pObj;
			v.mediumIOR = 1.0;
			v.enclosingIOR = 1.0;
			v.insideObject = false;
			v.bOpenSheet = true;
			v.bProvablyNoInterior = false;
			v.bGeomNormalOrientedToRay = true;
			v.bGeomNormalOpposesArrival = true;

			IORStack insideStack( 1.0 );
			insideStack.SetCurrentObject( pObj );
			insideStack.push( 1.6 );
			IORStack wrongOutsideStack( 1.0 );
			wrongOutsideStack.SetCurrentObject( pObj );

			const Scalar pdfInside  = evalDirect( wiIn, wiOut, insideStack, true, false, true );
			const Scalar pdfOutside = evalDirect( wiIn, wiOut, wrongOutsideStack, true, false, true );
			const Scalar pdfActual  = PathVertexEval::EvalPdfAtVertex( v, wiIn, wiOut );
			Check( std::fabs( pdfInside - pdfOutside ) > 0.2 * pdfInside,
				"Double-sided closed mesh fixture separates inside vs outside reverse PDF" );
			Check( std::fabs( pdfActual - pdfInside ) <= 1e-12 * pdfInside,
				"StackFor flips side on double-sided closed mesh (bOpenSheet=true, bProvablyNoInterior=false)" );
		}

		pMat->release();
		pIor->release();
		pAx->release();
		pAy->release();
	}

	// -----------------------------------------------------------------
	// 1. Rough dielectric white-furnace across PT / BDPT / VCM x Pel / NM / HWSS
	//    Tightened to 16x16 @ 128 spp with +/-4% furnace bound and +/-3.5% PT parity
	//    so a bidirectional MIS regression (previously +35%!) fails loudly.
	// -----------------------------------------------------------------
	void JourneyRoughDielectricFurnace()
	{
		std::cout << "--- Journey 1: rough_dielectric_material furnace (PT/BDPT/VCM x Pel/NM/HWSS) ---\n";
		const std::string body =
			"RISE ASCII SCENE 7\n"
			"film\n{\n\twidth 16\n\theight 16\n}\n\n"
			"pinhole_camera\n{\n\tlocation 0 0 2.5\n\tlookat 0 0 0\n\tup 0 1 0\n\tfov 30\n}\n\n"
			"uniformcolor_painter\n{\n\tname env_white\n\tcolor 1 1 1\n}\n\n"
			"rough_dielectric_material\n{\n\tname mat_rg\n\tior 1.5\n\talphax 0.18\n\talphay 0.28\n}\n\n"
			"sphere_geometry\n{\n\tname geo_sph\n\tradius 1.0\n}\n\n"
			"standard_object\n{\n\tname obj_sph\n\tgeometry geo_sph\n\tmaterial mat_rg\n}\n\n"
			"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n";

		double ptLum[3] = { 0, 0, 0 };
		for( Integrator integ : { Integrator::PT, Integrator::BDPT, Integrator::VCM } ) {
			int dIdx = 0;
			for( Domain dom : { Domain::Pel, Domain::SpectralNM, Domain::SpectralHWSS } ) {
				const std::string tag = "rg_" + TagOf( integ, dom );
				const RenderMean m = RenderScene( body + MakeRasterizerChunk( integ, dom, 128, "env_white" ), tag.c_str() );
				std::printf( "  %-12s lum=%.4f (%.4f, %.4f, %.4f)\n", tag.c_str(), m.lum, m.r, m.g, m.b );
				Check( m.ok, tag + ": renders finite" );
				Check( std::fabs( m.lum - 1.0 ) < 0.04, tag + ": white furnace energy conservation within 4% of 1.0" );
				if( integ == Integrator::PT ) {
					ptLum[dIdx] = m.lum;
				} else if( ptLum[dIdx] > 0.0 ) {
					const double rel = std::fabs( m.lum - ptLum[dIdx] ) / ptLum[dIdx];
					Check( rel < 0.035, tag + ": agrees with PT within 3.5% (MIS balance)" );
				}
				++dIdx;
			}
		}
	}

	// -----------------------------------------------------------------
	// 5. Nested rough dielectric (glass n=1.6 inside water shell n=1.33)
	//    White-furnace PT / BDPT / VCM parity verifies enclosingIOR tracking.
	// -----------------------------------------------------------------
	void JourneyNestedRoughDielectricFurnace()
	{
		std::cout << "--- Journey 5: nested rough glass (1.6) inside rough water (1.33) furnace ---\n";
		const std::string body =
			"RISE ASCII SCENE 7\n"
			"film\n{\n\twidth 16\n\theight 16\n}\n\n"
			"pinhole_camera\n{\n\tlocation 0 0 3.2\n\tlookat 0 0 0\n\tup 0 1 0\n\tfov 28\n}\n\n"
			"uniformcolor_painter\n{\n\tname env_white\n\tcolor 1 1 1\n}\n\n"
			"rough_dielectric_material\n{\n\tname mat_water\n\tior 1.33\n\talphax 0.14\n\talphay 0.14\n}\n\n"
			"rough_dielectric_material\n{\n\tname mat_glass\n\tior 1.60\n\talphax 0.22\n\talphay 0.22\n}\n\n"
			"sphere_geometry\n{\n\tname geo_outer\n\tradius 1.2\n}\n\n"
			"sphere_geometry\n{\n\tname geo_inner\n\tradius 0.65\n}\n\n"
			"standard_object\n{\n\tname obj_water\n\tgeometry geo_outer\n\tmaterial mat_water\n}\n\n"
			"standard_object\n{\n\tname obj_glass\n\tgeometry geo_inner\n\tmaterial mat_glass\n}\n\n"
			"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n";

		for( Domain dom : { Domain::Pel, Domain::SpectralHWSS } ) {
			double ptBase = 0.0;
			for( Integrator integ : { Integrator::PT, Integrator::BDPT, Integrator::VCM } ) {
				const std::string tag = "nested_" + TagOf( integ, dom );
				const RenderMean m = RenderScene( body + MakeRasterizerChunk( integ, dom, 128, "env_white" ), tag.c_str() );
				std::printf( "  %-16s lum=%.4f (%.4f, %.4f, %.4f)\n", tag.c_str(), m.lum, m.r, m.g, m.b );
				Check( m.ok, tag + ": renders finite" );
				Check( std::fabs( m.lum - 1.0 ) < 0.05, tag + ": nested white furnace within 5% of 1.0" );
				if( integ == Integrator::PT ) ptBase = m.lum;
				else if( ptBase > 0.0 ) {
					Check( std::fabs( m.lum - ptBase ) / ptBase < 0.04, tag + ": nested agrees with PT within 4%" );
				}
			}
		}
	}

	// -----------------------------------------------------------------
	// 6. Double-sided closed indexedmesh_geometry icosahedron with
	//    rough_dielectric_material (no 90-degree corner TIR trapping).
	//    Verifies BDPT/VCM reverse PDF flips sides on double-sided closed meshes.
	// -----------------------------------------------------------------
	void JourneyDoubleSidedMeshRoughDielectricFurnace()
	{
		std::cout << "--- Journey 6: double-sided closed mesh rough_dielectric furnace ---\n";
		// Unit icosahedron emitted with per-face vertices (60 vertices, 20 flat
		// outward-wound triangles, double_sided TRUE) so shading normal == geometric
		// normal with zero grazing-terminator clipping.
		const double phi = 1.6180339887498948482;
		const double invL = 1.0 / std::sqrt( 1.0 + phi * phi );
		const double a = invL;
		const double b = phi * invL;
		const double verts[12][3] = {
			{ -a,  b,  0 }, {  a,  b,  0 }, { -a, -b,  0 }, {  a, -b,  0 },
			{  0, -a,  b }, {  0,  a,  b }, {  0, -a, -b }, {  0,  a, -b },
			{  b,  0, -a }, {  b,  0,  a }, { -b,  0, -a }, { -b,  0,  a }
		};
		const int tris[20][3] = {
			{ 0, 11,  5 }, { 0,  5,  1 }, { 0,  1,  7 }, { 0,  7, 10 }, { 0, 10, 11 },
			{ 1,  5,  9 }, { 5, 11,  4 }, {11, 10,  2 }, {10,  7,  6 }, { 7,  1,  8 },
			{ 3,  9,  4 }, { 3,  4,  2 }, { 3,  2,  6 }, { 3,  6,  8 }, { 3,  8,  9 },
			{ 4,  9,  5 }, { 2,  4, 11 }, { 6,  2, 10 }, { 8,  6,  7 }, { 9,  8,  1 }
		};
		std::ostringstream os;
		os << "RISE ASCII SCENE 7\n"
		   << "film\n{\n\twidth 16\n\theight 16\n}\n\n"
		   << "pinhole_camera\n{\n\tlocation 0.2 0.1 2.8\n\tlookat 0 0 0\n\tup 0 1 0\n\tfov 28\n}\n\n"
		   << "uniformcolor_painter\n{\n\tname env_white\n\tcolor 1 1 1\n}\n\n"
		   << "rough_dielectric_material\n{\n\tname mat_rg\n\tior 1.5\n\talphax 0.20\n\talphay 0.20\n}\n\n"
		   << "indexedmesh_geometry\n{\n\tname geo_ico\n";
		for( int i = 0; i < 20; ++i ) {
			for( int k = 0; k < 3; ++k ) {
				const int vi = tris[i][k];
				os << "\tvertex " << verts[vi][0] << " " << verts[vi][1] << " " << verts[vi][2] << "\n";
			}
		}
		for( int i = 0; i < 20; ++i ) {
			os << "\ttriangle " << (3*i) << " " << (3*i+1) << " " << (3*i+2) << "\n";
		}
		os << "\tdouble_sided TRUE\n}\n\n"
		   << "standard_object\n{\n\tname obj_ico\n\tgeometry geo_ico\n\tmaterial mat_rg\n}\n\n"
		   << "standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n";
		const std::string body = os.str();

		for( Domain dom : { Domain::Pel, Domain::SpectralHWSS } ) {
			double ptBase = 0.0;
			for( Integrator integ : { Integrator::PT, Integrator::BDPT, Integrator::VCM } ) {
				const std::string tag = "dsmesh_" + TagOf( integ, dom );
				const RenderMean m = RenderScene( body + MakeRasterizerChunk( integ, dom, 128, "env_white" ), tag.c_str() );
				std::printf( "  %-16s lum=%.4f (%.4f, %.4f, %.4f)\n", tag.c_str(), m.lum, m.r, m.g, m.b );
				Check( m.ok, tag + ": renders finite" );
				Check( std::fabs( m.lum - 1.0 ) < 0.05, tag + ": double-sided mesh white furnace within 5% of 1.0" );
				if( integ == Integrator::PT ) ptBase = m.lum;
				else if( ptBase > 0.0 ) {
					Check( std::fabs( m.lum - ptBase ) / ptBase < 0.04, tag + ": double-sided mesh agrees with PT within 4%" );
				}
			}
		}
	}

	// -----------------------------------------------------------------
	// 2. Thin-film GGX material render across PT / BDPT / VCM x Pel / NM / HWSS
	// -----------------------------------------------------------------
	void JourneyThinFilmGGX()
	{
		std::cout << "--- Journey 2: ggx_material (fresnel_mode thinfilm) across PT/BDPT/VCM x Pel/NM/HWSS ---\n";
		const std::string body =
			"RISE ASCII SCENE 7\n"
			"film\n{\n\twidth 8\n\theight 8\n}\n\n"
			"pinhole_camera\n{\n\tlocation 0 0 2.5\n\tlookat 0 0 0\n\tup 0 1 0\n\tfov 30\n}\n\n"
			"uniformcolor_painter\n{\n\tname env_white\n\tcolor 1 1 1\n}\n\n"
			"uniformcolor_painter\n{\n\tname p_black\n\tcolor 0 0 0\n}\n\n"
			"uniformcolor_painter\n{\n\tname p_spec\n\tcolor 1 1 1\n}\n\n"
			"ggx_material\n{\n\tname mat_tf\n\trd p_black\n\trs p_spec\n"
			"\talphax 0.15\n\talphay 0.15\n\tfresnel_mode thinfilm\n"
			"\tior 1.5\n\textinction 0.0\n\tfilm_ior 1.38\n\tfilm_thickness 420\n}\n\n"
			"sphere_geometry\n{\n\tname geo_sph\n\tradius 1.0\n}\n\n"
			"standard_object\n{\n\tname obj_sph\n\tgeometry geo_sph\n\tmaterial mat_tf\n}\n\n"
			"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n";

		double pelLum = 0.0;
		for( Integrator integ : { Integrator::PT, Integrator::BDPT, Integrator::VCM } ) {
			for( Domain dom : { Domain::Pel, Domain::SpectralNM, Domain::SpectralHWSS } ) {
				const std::string tag = "tf_" + TagOf( integ, dom );
				const RenderMean m = RenderScene( body + MakeRasterizerChunk( integ, dom, 32, "env_white" ), tag.c_str() );
				std::printf( "  %-12s lum=%.4f (%.4f, %.4f, %.4f)\n", tag.c_str(), m.lum, m.r, m.g, m.b );
				Check( m.ok, tag + ": renders finite" );
				Check( m.lum > 0.01 && m.lum < 1.05, tag + ": physically bounded reflection" );
				if( integ == Integrator::PT && dom == Domain::Pel ) pelLum = m.lum;
			}
		}
		Check( pelLum > 0.02, "thinfilm GGX PT Pel baseline non-black" );
	}

	// -----------------------------------------------------------------
	// 3. Anti-reflective dielectric_material (ar_layer) reduces normal reflection
	// -----------------------------------------------------------------
	void JourneyDielectricARCoating()
	{
		std::cout << "--- Journey 3: dielectric_material ar_layer reduces normal-incidence glare ---\n";
		auto makeScene = [&]( bool withAR, Integrator integ, Domain dom ) {
			std::ostringstream os;
			os << "RISE ASCII SCENE 7\n"
			   << "film\n{\n\twidth 8\n\theight 8\n}\n\n"
			   << "pinhole_camera\n{\n\tlocation 0 0 2.0\n\tlookat 0 0 0\n\tup 0 1 0\n\tfov 15\n}\n\n"
			   << "uniformcolor_painter\n{\n\tname p_emit\n\tcolor 20 20 20\n}\n\n"
			   << "lambertian_luminaire_material\n{\n\tname mat_light\n\texitance p_emit\n\tscale 1\n\tmaterial none\n}\n\n"
			   << "clippedplane_geometry\n{\n\tname geo_light\n\tpta -2 -2 3\n\tptb 2 -2 3\n\tptc 2 2 3\n\tptd -2 2 3\n\tdoublesided TRUE\n}\n\n"
			   << "standard_object\n{\n\tname obj_light\n\tgeometry geo_light\n\tmaterial mat_light\n}\n\n"
			   << "dielectric_material\n{\n\tname mat_glass\n\ttau 0.0\n\tior 1.52\n\tscattering 100000\n";
			if( withAR ) {
				// Quarter-wave MgF2 coating around 550nm (n=1.38, d=100nm) cuts ~4.3% reflection to ~1.3%
				os << "\tar_layer 1.38 100\n";
			}
			os << "}\n\n"
			   << "clippedplane_geometry\n{\n\tname geo_plate\n\tpta -2 -2 0\n\tptb 2 -2 0\n\tptc 2 2 0\n\tptd -2 2 0\n\tdoublesided TRUE\n}\n\n"
			   << "standard_object\n{\n\tname obj_plate\n\tgeometry geo_plate\n\tmaterial mat_glass\n}\n\n"
			   << "standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n"
			   << MakeRasterizerChunk( integ, dom, 32, nullptr );
			return os.str();
		};

		for( Integrator integ : { Integrator::PT, Integrator::BDPT, Integrator::VCM } ) {
			for( Domain dom : { Domain::Pel, Domain::SpectralHWSS } ) {
				const std::string tag = TagOf( integ, dom );
				const RenderMean bare = RenderScene( makeScene( false, integ, dom ), ( "ar_bare_" + tag ).c_str() );
				const RenderMean coat = RenderScene( makeScene( true, integ, dom ), ( "ar_coat_" + tag ).c_str() );
				std::printf( "  %-10s bare=%.4f  coated=%.4f  ratio=%.3f\n",
					tag.c_str(), bare.lum, coat.lum, ( bare.lum > 0 ? coat.lum / bare.lum : -1.0 ) );
				Check( bare.ok && coat.ok, "AR " + tag + ": both bare and coated render finite" );
				Check( bare.lum > 0.1, "AR " + tag + ": bare glass reflects bright frontal source" );
				Check( coat.lum < 0.65 * bare.lum, "AR " + tag + ": quarter-wave MgF2 significantly suppresses normal reflection" );
			}
		}
	}

	// -----------------------------------------------------------------
	// 4. Nested absorbing interior_medium inside rough_dielectric_material
	// -----------------------------------------------------------------
	void JourneyNestedAbsorbingMedia()
	{
		std::cout << "--- Journey 4: rough_dielectric_material + absorbing interior_medium ---\n";
		auto makeScene = [&]( double sigmaA, Integrator integ, Domain dom ) {
			std::ostringstream os;
			os << "RISE ASCII SCENE 7\n"
			   << "film\n{\n\twidth 8\n\theight 8\n}\n\n"
			   << "pinhole_camera\n{\n\tlocation 0 0 2.6\n\tlookat 0 0 0\n\tup 0 1 0\n\tfov 28\n}\n\n"
			   << "uniformcolor_painter\n{\n\tname env_white\n\tcolor 1 1 1\n}\n\n"
			   << "homogeneous_medium\n{\n\tname med_tint\n\tabsorption " << sigmaA << " " << sigmaA << " " << sigmaA
			   << "\n\tscattering 0 0 0\n\tphase isotropic\n}\n\n"
			   << "rough_dielectric_material\n{\n\tname mat_rg\n\tior 1.45\n\talphax 0.12\n\talphay 0.12\n}\n\n"
			   << "sphere_geometry\n{\n\tname geo_sph\n\tradius 1.0\n}\n\n"
			   << "standard_object\n{\n\tname obj_sph\n\tgeometry geo_sph\n\tmaterial mat_rg\n\tinterior_medium med_tint\n}\n\n"
			   << "standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n"
			   << MakeRasterizerChunk( integ, dom, 32, "env_white" );
			return os.str();
		};

		for( Integrator integ : { Integrator::PT, Integrator::BDPT, Integrator::VCM } ) {
			for( Domain dom : { Domain::Pel, Domain::SpectralHWSS } ) {
				const std::string tag = TagOf( integ, dom );
				const RenderMean clearM = RenderScene( makeScene( 0.0, integ, dom ), ( "med_clear_" + tag ).c_str() );
				const RenderMean tintM  = RenderScene( makeScene( 1.2, integ, dom ), ( "med_tint_" + tag ).c_str() );
				std::printf( "  %-10s clear=%.4f  tinted=%.4f  ratio=%.3f\n",
					tag.c_str(), clearM.lum, tintM.lum, ( clearM.lum > 0 ? tintM.lum / clearM.lum : -1.0 ) );
				Check( clearM.ok && tintM.ok, "Media " + tag + ": both clear and absorbing render finite" );
				Check( tintM.lum > 0.01 && tintM.lum < 0.70 * clearM.lum,
					"Media " + tag + ": absorbing interior_medium attenuates rough dielectric transmission" );
			}
		}
	}
}

int main()
{
	std::cout << "=== RoughDielectricAndThinFilmRenderJourneyTest (J2) ===\n";
	JourneyReversePdfUnitCheck();
	JourneyRoughDielectricFurnace();
	JourneyNestedRoughDielectricFurnace();
	JourneyDoubleSidedMeshRoughDielectricFurnace();
	JourneyThinFilmGGX();
	JourneyDielectricARCoating();
	JourneyNestedAbsorbingMedia();
	std::cout << "\n=== J2 Summary: " << g_pass << " passed, " << g_fail << " failed ===\n";
	return g_fail ? 1 : 0;
}
