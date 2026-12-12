//////////////////////////////////////////////////////////////////////
//
//  HyperspectralRadiometricRasterizer.cpp - Raw radiometric fixed-
//    wavelength hyperspectral rasterizer (P6b).
//
//  Outputs per-band spectral radiance density (W m^-2 sr^-1 nm^-1)
//  EXRs, optional derived observables via composite trapezoidal
//  quadrature, resumable checkpoints, and an atomic JSON manifest.
//
//  Strict-FP TU: compiled without -ffast-math to preserve exact
//  IEEE-754 binary64 radiometric accounting.
//
//  Tabs: 4
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#if defined(__FAST_MATH__)
#error "HyperspectralRadiometricRasterizer.cpp must be compiled without -ffast-math"
#endif

#include "pch.h"
#include "HyperspectralRadiometricRasterizer.h"
#include "RadiometricCheckpoint.h"
#include "PixelBasedRasterizerHelper.h"
#include "../Utilities/Transformable.h"
#include "../Interfaces/IAnimator.h"
#include "../Materials/HeterogeneousMedium.h"
#include "RadiometricPublication.h"
#include "SpectralSourceDomain.h"
#include "RayCaster.h"
#include "RadianceMap.h"
#include "HosekWilkieSpectralRadianceMap.h"
#include "../RasterImages/RadiometricEXRWriter.h"
#include "../RasterImages/EXRWriter.h"
#include "../Painters/SpectralColorPainter.h"
#include "../Painters/BlackBodyPainter.h"
#include "../Painters/Function1DSpectralPainter.h"
#include "../Shaders/PathTracingIntegrator.h"
#ifndef NO_EXR_SUPPORT
#include <ImfDoubleAttribute.h>
#include <ImfStringAttribute.h>
#endif
#include "../Managers/ObjectManager.h"
#include "../Interfaces/ILightManager.h"
#include "../Interfaces/ICamera.h"
#include "../Interfaces/IFilm.h"
#include "../Interfaces/IRadianceMap.h"
#include "../Lights/PointLight.h"
#include "../Lights/SpotLight.h"
#include "../Lights/DirectionalLight.h"
#include "../Materials/HyLIoS/HyLIoSSkinMaterial.h"
#include "../Interfaces/IEmitter.h"
#include "../Interfaces/IBSDF.h"
#include "../Utilities/SobolSampler.h"
#include "../Utilities/RandomNumbers.h"
#include "../Utilities/ThreadPool.h"
#include "../Utilities/RISECBOR64.h"
#include "../Utilities/DiskFileWriteBuffer.h"
#include "../Utilities/Log/Log.h"
#include "../Agent/Json.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <typeinfo>

using namespace RISE;
using namespace RISE::Implementation;

namespace {

std::string ToLowerASCII( const std::string& s )
{
	std::string out;
	out.reserve( s.size() );
	for( unsigned char c : s ) {
		out.push_back( static_cast<char>( std::tolower( c ) ) );
	}
	return out;
}

std::uint64_t SplitMix64( std::uint64_t x ) noexcept
{
	x += 0x9e3779b97f4a7c15ULL;
	x = ( x ^ ( x >> 30 ) ) * 0xbf58476d1ce4e5b9ULL;
	x = ( x ^ ( x >> 27 ) ) * 0x94d049bb133111ebULL;
	return x ^ ( x >> 31 );
}

std::string FormatWavelengthTag( const double nm )
{
	char buf[64];
	const double rounded = std::round( nm );
	if( std::fabs( nm - rounded ) < 1e-6 ) {
		std::snprintf( buf, sizeof( buf ), "%.0fnm", rounded );
	} else {
		std::snprintf( buf, sizeof( buf ), "%.2fnm", nm );
	}
	return std::string( buf );
}

bool WriteTextFileAtomic( const std::string& path, const std::string& content, std::string& error )
{
	try {
		const std::filesystem::path target( path );
		if( target.has_parent_path() && !target.parent_path().empty() ) {
			std::filesystem::create_directories( target.parent_path() );
		}
		const std::filesystem::path tmp = target.string() + ".tmp";
		{
			std::ofstream ofs( tmp, std::ios::binary | std::ios::trunc );
			if( !ofs.good() ) {
				error = "failed to open temporary manifest file: " + tmp.string();
				return false;
			}
			ofs.write( content.data(), static_cast<std::streamsize>( content.size() ) );
			ofs.flush();
			if( !ofs.good() ) {
				error = "failed to write temporary manifest file: " + tmp.string();
				return false;
			}
		}
		std::error_code ec;
		std::filesystem::rename( tmp, target, ec );
		if( ec ) {
			std::filesystem::remove( tmp, ec );
			error = "failed to atomically rename manifest file to " + path;
			return false;
		}
		return true;
	} catch( const std::exception& ex ) {
		error = ex.what();
		return false;
	}
}

bool IsAllowedPixelFilter( const std::string& filterName )
{
	const std::string lower = ToLowerASCII( filterName );
	return lower.empty() || lower == "box" || lower == "triangle" || lower == "gaussian";
}

bool IsSupportedObservable( const std::string& obs )
{
	const std::string lower = ToLowerASCII( obs );
	return lower.empty() ||
		lower == "radiance_density" ||
		lower == "band_integrated" ||
		lower == "band_average" ||
		lower == "sensor_energy" ||
		lower == "sensor_photon";
}

std::string CanonicalObservable( const std::string& obs )
{
	const std::string lower = ToLowerASCII( obs );
	return lower.empty() ? std::string( "radiance_density" ) : lower;
}

std::string ObservableUnits( const std::string& canonicalObs )
{
	if( canonicalObs == "band_integrated" ) return "W m^-2 sr^-1";
	if( canonicalObs == "band_average" )    return "W m^-2 sr^-1 nm^-1";
	if( canonicalObs == "sensor_energy" )   return "W m^-2 sr^-1 (sensor-weighted)";
	if( canonicalObs == "sensor_photon" )   return "photons s^-1 m^-2 sr^-1 (sensor-weighted)";
	return "W m^-2 sr^-1 nm^-1";
}

// Evaluates a sorted (wavelength_nm, weight) sensor response curve with
// endpoint clamping and linear interpolation between adjacent samples.
double EvalSensorResponse(
	const std::vector<std::pair<double, double>>& curve,
	const double nm
	)
{
	if( curve.empty() ) return 0.0;
	if( nm <= curve.front().first ) return curve.front().second;
	if( nm >= curve.back().first )  return curve.back().second;
	auto it = std::lower_bound( curve.begin(), curve.end(), nm,
		[]( const std::pair<double, double>& a, const double v ) { return a.first < v; } );
	if( it == curve.begin() ) return it->second;
	if( it == curve.end() )   return curve.back().second;
	if( it->first == nm )     return it->second;
	const auto prev = std::prev( it );
	const double t = ( nm - prev->first ) / ( it->first - prev->first );
	return ( 1.0 - t ) * prev->second + t * it->second;
}

// Atomically writes a single-channel FP32 OpenEXR for a derived radiometric
// observable, refusing negative, non-finite, or positive-underflowing values.
bool WriteDerivedObservableEXR(
	const std::string& path,
	const std::uint32_t width,
	const std::uint32_t height,
	const double pixelAR,
	const std::vector<double>& values,
	const std::string& observableName,
	const std::string& units,
	const std::vector<double>& wavelengths,
	const std::uint64_t spp,
	const std::uint64_t seed,
	const double hcJm,
	std::string& error
	)
{
#ifdef NO_EXR_SUPPORT
	(void)path; (void)width; (void)height; (void)pixelAR; (void)values;
	(void)observableName; (void)units; (void)wavelengths; (void)spp; (void)seed; (void)hcJm;
	error = "derived radiometric EXR output unavailable: NO_EXR_SUPPORT";
	return false;
#else
	error.clear();
	if( width == 0 || height == 0 ||
		width > static_cast<std::uint32_t>( std::numeric_limits<int>::max() ) ||
		height > static_cast<std::uint32_t>( std::numeric_limits<int>::max() ) )
	{
		error = "derived observable dimensions outside valid OpenEXR integer range";
		return false;
	}
	if( !std::isfinite( pixelAR ) || !( pixelAR > 0.0 ) ||
		pixelAR > static_cast<double>( std::numeric_limits<float>::max() ) ||
		static_cast<float>( pixelAR ) == 0.0f )
	{
		error = "derived observable pixel aspect ratio is not representable as positive OpenEXR FLOAT";
		return false;
	}
	const std::size_t expected = static_cast<std::size_t>( width ) * static_cast<std::size_t>( height );
	if( values.size() != expected ) {
		error = "derived observable buffer size mismatch";
		return false;
	}
	for( double v : values ) {
		if( !std::isfinite( v ) || v < 0.0 || v > static_cast<double>( std::numeric_limits<float>::max() ) ) {
			error = "derived observable value outside finite non-negative FLOAT range";
			return false;
		}
		if( v > 0.0 && static_cast<float>( v ) == 0.0f ) {
			error = "derived observable positive value underflows FLOAT output";
			return false;
		}
	}
	DiskFileWriteBuffer::WriteDiagnostics diagnostics;
	const bool ok = DiskFileWriteBuffer::WriteAtomically( path, [&]( DiskFileWriteBuffer& file ) {
		try {
			OStreamWrapper stream( file, BufferPosition( file ) );
			Imf::Header header( static_cast<int>( width ), static_cast<int>( height ) );
			header.compression() = Imf::ZIP_COMPRESSION;
			header.pixelAspectRatio() = static_cast<float>( pixelAR );
			header.insert( "rise.pixel_aspect_ratio", Imf::DoubleAttribute( pixelAR ) );
			header.channels().insert( "observable", Imf::Channel( Imf::FLOAT ) );
			header.insert( "rise.radiometric_record", Imf::StringAttribute( "radiometric_derived_observable_v1" ) );
			header.insert( "rise.observable", Imf::StringAttribute( observableName ) );
			header.insert( "rise.units", Imf::StringAttribute( units ) );
			header.insert( "rise.quadrature", Imf::StringAttribute( "composite_trapezoidal_v1" ) );
			header.insert( "rise.sweep_first_nm", Imf::DoubleAttribute( wavelengths.front() ) );
			header.insert( "rise.sweep_last_nm", Imf::DoubleAttribute( wavelengths.back() ) );
			header.insert( "rise.sweep_nodes", Imf::StringAttribute( std::to_string( wavelengths.size() ) ) );
			header.insert( "rise.target_samples", Imf::StringAttribute( std::to_string( spp ) ) );
			header.insert( "rise.seed", Imf::StringAttribute( std::to_string( seed ) ) );
			if( observableName == "sensor_photon" ) {
				header.insert( "rise.photon_conversion_hc_J_m", Imf::DoubleAttribute( hcJm ) );
			}
			std::vector<float> row( width );
			Imf::FrameBuffer fb;
			fb.insert( "observable", Imf::Slice( Imf::FLOAT, reinterpret_cast<char*>( row.data() ), sizeof( float ), 0 ) );
			Imf::OutputFile output( stream, header );
			output.setFrameBuffer( fb );
			for( std::uint32_t y = 0; y < height; ++y ) {
				for( std::uint32_t x = 0; x < width; ++x ) {
					row[x] = static_cast<float>( values[static_cast<std::size_t>( y ) * width + x] );
				}
				output.writePixels( 1 );
			}
			return !stream.Failed();
		} catch( const std::exception& ex ) {
			error = ex.what();
			return false;
		}
	}, DiskFileWriteBuffer::StagingPolicy::Required, &diagnostics );
	if( !ok ) {
		if( error.empty() ) {
			error = "derived observable EXR write failed: " + diagnostics.operation + ": " + diagnostics.error.message();
		}
		if( !diagnostics.recoveryPath.empty() ) {
			error += "; completed output retained for recovery at '" + diagnostics.recoveryPath + "'";
		}
	}
	return ok;
#endif
}

std::string ComputeSceneFingerprintHex(
	const IScene& scene,
	const std::vector<double>& wavelengths
	)
{
	RISECBOR64::SHA256Accumulator sha;
	auto feedBytes = [&]( const void* data, const std::size_t n ) {
		if( n > 0 ) {
			sha.Update( reinterpret_cast<const unsigned char*>( data ), n );
		}
	};
	auto feedU64 = [&]( const std::uint64_t v ) {
		feedBytes( &v, sizeof( v ) );
	};
	auto feedDouble = [&]( const double v ) {
		const double canon = ( v == 0.0 ) ? 0.0 : v;
		std::uint64_t bits = 0;
		std::memcpy( &bits, &canon, sizeof( bits ) );
		feedU64( bits );
	};
	auto feedStr = [&]( const std::string& s ) {
		feedU64( static_cast<std::uint64_t>( s.size() ) );
		feedBytes( s.data(), s.size() );
	};
	auto feedPoint = [&]( const Point3& p ) {
		feedDouble( static_cast<double>( p.x ) );
		feedDouble( static_cast<double>( p.y ) );
		feedDouble( static_cast<double>( p.z ) );
	};
	auto feedVec = [&]( const Vector3& v ) {
		feedDouble( static_cast<double>( v.x ) );
		feedDouble( static_cast<double>( v.y ) );
		feedDouble( static_cast<double>( v.z ) );
	};

	feedStr( "rise_hyperspectral_scene_fp_v1" );

	// 1. Camera fingerprint via 5 canonical probe rays across the film.
	if( const ICamera* pCam = scene.GetCamera() ) {
		feedU64( 1u );
		feedStr( typeid( *pCam ).name() );
		const IFilm* pFilm = scene.GetFilm();
		const double fw = pFilm ? static_cast<double>( pFilm->GetWidth() ) : 1.0;
		const double fh = pFilm ? static_cast<double>( pFilm->GetHeight() ) : 1.0;
		const double probes[5][2] = {
			{ 0.5 * fw, 0.5 * fh },
			{ 0.0,      0.0      },
			{ fw,       0.0      },
			{ 0.0,      fh       },
			{ fw,       fh       }
		};
		const RandomNumberGenerator fpRng( 0u );
		RuntimeContext rc( fpRng, RuntimeContext::PASS_NORMAL, false );
		for( int k = 0; k < 5; ++k ) {
			Ray r;
			const bool ok = pCam->GenerateRay( rc, r, Point2( probes[k][0], probes[k][1] ) );
			feedU64( ok ? 1u : 0u );
			if( ok ) {
				feedPoint( r.origin );
				feedVec( r.Dir() );
			}
		}
	} else {
		feedU64( 0u );
	}

	// 2. Global environment / radiance map across 6 cardinal directions and sweep wavelengths.
	const Vector3 cardinals[6] = {
		Vector3(  1,  0,  0 ), Vector3( -1,  0,  0 ),
		Vector3(  0,  1,  0 ), Vector3(  0, -1,  0 ),
		Vector3(  0,  0,  1 ), Vector3(  0,  0, -1 )
	};
	if( const IRadianceMap* pEnv = scene.GetGlobalRadianceMap() ) {
		feedU64( 1u );
		feedStr( typeid( *pEnv ).name() );
		const RasterizerState rast = { 0, 0 };
		for( double nm : wavelengths ) {
			for( int d = 0; d < 6; ++d ) {
				const Ray r( Point3( 0, 0, 0 ), cardinals[d] );
				feedDouble( static_cast<double>( pEnv->GetRadianceNM( r, rast, Scalar( nm ) ) ) );
			}
		}
	} else {
		feedU64( 0u );
	}

	// 3. Analytic lights (enabled state, position/direction, and spectral emission).
	if( const ILightManager* pLights = scene.GetLights() ) {
		const ILightManager::LightsList& lights = pLights->getLights();
		feedU64( static_cast<std::uint64_t>( lights.size() ) );
		for( const ILightPriv* pLight : lights ) {
			if( !pLight ) {
				feedU64( 0u );
				continue;
			}
			feedU64( 1u );
			feedStr( typeid( *pLight ).name() );
			feedU64( pLight->CanGeneratePhotons() ? 1u : 0u );
			feedPoint( pLight->position() );
			feedVec( pLight->emissionDirection() );
			feedDouble( static_cast<double>( pLight->emissionConeHalfAngle() ) );
			feedDouble( static_cast<double>( pLight->emissionInnerAngle() ) );
			feedDouble( static_cast<double>( pLight->emissionOuterAngle() ) );
			feedDouble( static_cast<double>( pLight->emissionEnergy() ) );
			for( double nm : wavelengths ) {
				for( int d = 0; d < 6; ++d ) {
					feedDouble( static_cast<double>( pLight->emittedRadianceNM( cardinals[d], Scalar( nm ) ) ) );
				}
			}
		}
	} else {
		feedU64( 0u );
	}

	// 4. Objects (visibility, bounds, transforms, materials, HyLIoS parameters, emitters, BSDF).
	struct ObjHasher final : public IEnumCallback<IObject>
	{
		std::function<void( const IObject& )> fn;
		bool operator()( const IObject& obj ) override
		{
			fn( obj );
			return true;
		}
	};
	if( const IObjectManager* pObjMgr = scene.GetObjects() ) {
		ObjHasher hasher;
		hasher.fn = [&]( const IObject& obj ) {
			feedU64( obj.IsWorldVisible() ? 1u : 0u );
			feedU64( obj.DoesCastShadows() ? 1u : 0u );
			feedU64( obj.DoesReceiveShadows() ? 1u : 0u );
			const BoundingBox bb = obj.getBoundingBox();
			feedPoint( bb.ll );
			feedPoint( bb.ur );
			if( const IGeometry* pGeom = obj.GetGeometry() ) {
				feedU64( 1u );
				feedStr( typeid( *pGeom ).name() );
			} else {
				feedU64( 0u );
			}
			// Probe object geometry along 6 axis-aligned rays through its bounding-box
			// center so internal shape edits preserving bounds/transforms still change
			// the scene fingerprint.
			{
				const Point3 center(
					Scalar( 0.5 ) * ( bb.ll.x + bb.ur.x ),
					Scalar( 0.5 ) * ( bb.ll.y + bb.ur.y ),
					Scalar( 0.5 ) * ( bb.ll.z + bb.ur.z ) );
				const Vector3 diag = Vector3Ops::mkVector3( bb.ur, bb.ll );
				const Scalar span = std::max( Scalar( 1.0 ), Vector3Ops::Magnitude( diag ) );
				const RasterizerState rast = { 0, 0 };
				for( int d = 0; d < 6; ++d ) {
					const Ray pr(
						Point3Ops::mkPoint3( center, cardinals[d] * ( -span ) ),
						cardinals[d] );
					RayIntersection pri( pr, rast );
					obj.IntersectRay( pri, span * Scalar( 2.5 ), true, true, false );
					feedU64( pri.geometric.bHit ? 1u : 0u );
					if( pri.geometric.bHit ) {
						feedDouble( static_cast<double>( pri.geometric.range ) );
						feedPoint( pri.geometric.ptIntersection );
						feedVec( pri.geometric.vNormal );
					}
				}
			}
			if( const Matrix4* pMx = obj.GetFinalTransformMatrixPtr() ) {
				feedU64( 1u );
				const Scalar elems[16] = {
					pMx->_00, pMx->_01, pMx->_02, pMx->_03,
					pMx->_10, pMx->_11, pMx->_12, pMx->_13,
					pMx->_20, pMx->_21, pMx->_22, pMx->_23,
					pMx->_30, pMx->_31, pMx->_32, pMx->_33
				};
				for( int idx = 0; idx < 16; ++idx ) {
					feedDouble( static_cast<double>( elems[idx] ) );
				}
			} else {
				feedU64( 0u );
			}
			const IMaterial* pMat = obj.GetMaterial();
			if( !pMat ) {
				feedU64( 0u );
				return;
			}
			feedU64( 1u );
			feedStr( typeid( *pMat ).name() );
			feedU64( static_cast<std::uint64_t>( pMat->GetPathDependence() ) );
			feedU64( pMat->IsHyperspectralSkin() ? 1u : 0u );
			if( const HyLIoSSkinMaterial* pHyLIoS = dynamic_cast<const HyLIoSSkinMaterial*>( pMat ) ) {
				const HyLIoSSkinMaterialSummary& s = pHyLIoS->GetSummary();
				feedStr( s.preset );
				feedStr( s.transportMode );
				feedStr( s.boundaryMode );
				feedStr( s.modelRevision );
				feedStr( s.dataRevision );
				feedStr( s.specimenSourcePath );
				feedStr( s.responseAssetPath );
				feedStr( s.contentSHA256 );
				feedStr( s.semanticSHA256 );
				feedStr( s.productionSHA256 );
				feedDouble( s.exteriorIOR );
				feedDouble( s.physicalScale );
				feedDouble( s.coveredFirstNm );
				feedDouble( s.coveredLastNm );
				const RasterizerState rast = { 0, 0 };
				RayIntersectionGeometric probe( Ray( Point3( 0, 0, 1 ), Vector3( 0, 0, -1 ) ), rast );
				probe.ptIntersection = Point3( 0, 0, 0 );
				probe.vNormal = Vector3( 0, 0, 1 );
				probe.vGeomNormal = Vector3( 0, 0, 1 );
				probe.onb.CreateFromW( probe.vNormal );
				feedDouble( pHyLIoS->EvaluateBoundaryRoughness( probe ) );
				const RISEPel& g = pHyLIoS->GetVisibleGuideRGB();
				feedDouble( static_cast<double>( g[0] ) );
				feedDouble( static_cast<double>( g[1] ) );
				feedDouble( static_cast<double>( g[2] ) );
			}
			if( const IEmitter* pEmit = pMat->GetEmitter() ) {
				feedU64( 1u );
				for( double nm : wavelengths ) {
					feedDouble( static_cast<double>( pEmit->averageRadiantExitanceNM( Scalar( nm ) ) ) );
				}
			} else {
				feedU64( 0u );
			}
			if( const IBSDF* pBSDF = pMat->GetBSDF() ) {
				feedU64( 1u );
				const RasterizerState rast = { 0, 0 };
				RayIntersectionGeometric probe( Ray( Point3( 0, 0, 1 ), Vector3( 0, 0, -1 ) ), rast );
				probe.ptIntersection = Point3( 0, 0, 0 );
				probe.vNormal = Vector3( 0, 0, 1 );
				probe.vGeomNormal = Vector3( 0, 0, 1 );
				probe.onb.CreateFromW( probe.vNormal );
				for( double nm : wavelengths ) {
					feedDouble( static_cast<double>( pBSDF->valueNM( Vector3( 0, 0, 1 ), probe, Scalar( nm ) ) ) );
				}
			} else {
				feedU64( 0u );
			}
		};
		pObjMgr->EnumerateObjects( hasher );
	}

	return sha.FinalHex();
}

std::string FireBinding(const IScene& scene)
{
 std::ostringstream binding;
 const auto append=[&](const IMedium* medium,const char* owner) {
  if(!medium||!medium->IsFireMedium())return;
  binding<<owner<<':'<<medium<<':'<<medium->GetFireOpticsRecordId();
  if(const auto* fire=dynamic_cast<const MultichannelHeterogeneousMedium*>(medium))
   binding<<':'<<fire->ForTest_FireMajorantGeneration()<<':'<<fire->ForTest_FireEmissionGeneration();
  binding<<';';
 };
 append(scene.GetGlobalMedium(),"global");
 if(const auto* objects=scene.GetObjects()) {
  struct Names: IEnumCallback<const char*> {std::vector<std::string> names;bool operator()(const char* const& n)override{names.push_back(n);return true;}} names;
  objects->EnumerateItemNames(names);std::sort(names.names.begin(),names.names.end());
  for(const auto& name:names.names)if(const auto* object=objects->GetItem(name.c_str()))append(object->GetInteriorMedium(),name.c_str());
 }
 return binding.str();
}

bool EncodeFireMetadata(const FrameStoreOutput::Metadata& metadata,RISECBOR64::Value& value,std::string& error)
{
 using V=RISECBOR64::Value;
 if(!FrameStoreOutput::ValidateFireOutputMetadata(metadata,error))return false;
 V resolved,renderer;
 if(!RISECBOR64::DecodeCanonical(metadata.resolvedRenderConfigCoreV1,resolved,&error)||
    !RISECBOR64::DecodeCanonical(metadata.rendererBuildV1,renderer,&error))return false;
 V::Values reasons,records;
 for(const auto& item:metadata.renderReasonCodes)reasons.push_back(V::String(item));
 for(const auto& item:metadata.activeFireOpticsRecordIds)records.push_back(V::String(item));
 value=V::MapValue({{"render_fidelity_status",V::String(metadata.renderFidelityStatus)},
  {"render_reason_codes",V::ArrayValue(reasons)},{"active_fire_optics_record_ids",V::ArrayValue(records)},
  {"active_fire_media",FrameStoreOutput::EncodeActiveFireMedia(metadata.activeFireMedia)},
  {"resolved_render_config_core_v1",resolved},{"renderer_build_v1",renderer},{"renderer_build_id",V::String(metadata.rendererBuildId)}});
 return true;
}

bool BuildProvenanceCBOR(
	const double nm,
	const std::uint32_t width,
	const std::uint32_t height,
	const std::uint64_t spp,
	const std::uint64_t seed,
	const std::vector<double>& sweepWls,
	const bool allowRGBUplift,
	const std::string& sceneFingerprint,
	const FrameStoreOutput::Metadata& fireMetadata,
	RISECBOR64::Bytes& outBytes,
	std::string& outError
	)
{
	using V = RISECBOR64::Value;
	V::Members fields = {
		{ "allow_rgb_uplift", V::Bool( allowRGBUplift ) },
		{ "height",           V::Unsigned( height ) },
		{ "rasterizer",       V::String( "hyperspectral_radiometric_v1" ) },
		{ "samples_per_pixel",V::Unsigned( spp ) },
		{ "scene_fingerprint",V::String( sceneFingerprint ) },
		{ "seed",             V::Unsigned( seed ) },
		{ "sweep_first_nm",   V::Float( sweepWls.front() ) },
		{ "sweep_last_nm",    V::Float( sweepWls.back() ) },
		{ "sweep_nodes",      V::Unsigned( sweepWls.size() ) },
		{ "wavelength_nm",    V::Float( nm ) },
		{ "width",            V::Unsigned( width ) }
	};
	if(!fireMetadata.renderFidelityStatus.empty()) {
		V fire;if(!EncodeFireMetadata(fireMetadata,fire,outError))return false;
		fields.push_back({"fire_provenance",fire});
	}
	return RISECBOR64::Encode( V::MapValue(fields), outBytes, &outError );
}

} // namespace

HyperspectralRadiometricRasterizer::HyperspectralRadiometricRasterizer(
	IRayCaster* pCaster_,
	const HyperspectralRadiometricConfig& config_
	) :
  pCaster( pCaster_ ),
  pIntegrator( 0 ),
  config( config_ ),
  lastCompleted( false )
{
	if( pCaster ) {
		pCaster->addref();
	}
	pIntegrator = new PathTracingIntegrator( ManifoldSolverConfig(), config.stabilityConfig );
	GlobalLog()->PrintNew( pIntegrator, __FILE__, __LINE__, "HyperspectralRadiometricRasterizer::pIntegrator" );
}

HyperspectralRadiometricRasterizer::~HyperspectralRadiometricRasterizer()
{
	safe_release( pIntegrator );
	safe_release( pCaster );
}

// Resolves either an explicit strictly increasing wavelength list or a uniform
// [lambdaBegin, lambdaEnd] sweep (stepped by lambdaStep, capped at 4096 nodes).
bool HyperspectralRadiometricRasterizer::ResolveWavelengths(
	std::vector<double>& outWavelengths,
	std::string& outError
	) const
{
	outWavelengths.clear();
	if( !config.wavelengthsNm.empty() ) {
		double prev = 0.0;
		for( double nm : config.wavelengthsNm ) {
			if( !std::isfinite( nm ) || nm <= prev ) {
				outError = "hyperspectral_radiometric_rasterizer: wavelengths must be finite, positive, and strictly increasing";
				return false;
			}
			prev = nm;
			outWavelengths.push_back( nm );
		}
		return true;
	}

	if( !std::isfinite( config.lambdaBegin ) || !std::isfinite( config.lambdaEnd ) ||
		!std::isfinite( config.lambdaStep ) || config.lambdaBegin <= 0.0 ||
		config.lambdaEnd < config.lambdaBegin || config.lambdaStep <= 0.0 )
	{
		outError = "hyperspectral_radiometric_rasterizer: invalid wavelength sweep bounds or step";
		return false;
	}

	const double span = config.lambdaEnd - config.lambdaBegin;
	const std::size_t maxSteps = 4096;
	const std::size_t nSteps = static_cast<std::size_t>( std::floor( span / config.lambdaStep + 1e-9 ) ) + 1;
	if( nSteps == 0 || nSteps > maxSteps ) {
		outError = "hyperspectral_radiometric_rasterizer: wavelength sweep node count out of range (1..4096)";
		return false;
	}
	outWavelengths.reserve( nSteps );
	for( std::size_t i = 0; i < nSteps; ++i ) {
		const double nm = config.lambdaBegin + static_cast<double>( i ) * config.lambdaStep;
		if( nm <= config.lambdaEnd + 1e-9 ) {
			outWavelengths.push_back( nm );
		}
	}
	return !outWavelengths.empty();
}

// Preflight gate: enforces config ABI, refuses bias controls (clamping,
// filter_glossy, OIDN, toneMap, negative-lobe filters), and checks sensor curve,
// HyLIoS band/delta-light constraints, and strict physical spectral sources.
bool HyperspectralRadiometricRasterizer::ValidateSceneAndConfig(
	const IScene& pScene,
	std::vector<double>& outWavelengths,
	std::string& outError
	) const
{
	if( config.structVersion != HyperspectralRadiometricConfig::kCurrentVersion ||
		config.structSize != sizeof( HyperspectralRadiometricConfig ) )
	{
		outError = "hyperspectral_radiometric_rasterizer: unsupported config struct version/size";
		return false;
	}

	if( !pCaster ) {
		outError = "hyperspectral_radiometric_rasterizer: null ray caster";
		return false;
	}

	if( !ResolveWavelengths( outWavelengths, outError ) ) {
		return false;
	}

	if( config.samplesPerPixel == 0 ) {
		outError = "hyperspectral_radiometric_rasterizer: samples_per_pixel must be >= 1";
		return false;
	}

	if( config.outputPrefix.empty() ) {
		outError = "hyperspectral_radiometric_rasterizer: output_prefix is required";
		return false;
	}

	// Mechanical preflight refusal of bias controls.
	if( config.stabilityConfig.directClamp > Scalar( 0 ) ||
		config.stabilityConfig.indirectClamp > Scalar( 0 ) )
	{
		outError = "hyperspectral_radiometric_rasterizer: clamping (direct_clamp / indirect_clamp > 0) is refused in raw radiometric mode";
		return false;
	}
	if( config.stabilityConfig.filterGlossy > Scalar( 0 ) ) {
		outError = "hyperspectral_radiometric_rasterizer: filter_glossy > 0 is refused in raw radiometric mode";
		return false;
	}
	if( config.oidnDenoise ) {
		outError = "hyperspectral_radiometric_rasterizer: OIDN denoising is refused in raw radiometric mode";
		return false;
	}
	if( config.toneMap ) {
		outError = "hyperspectral_radiometric_rasterizer: tone mapping is refused in raw radiometric mode";
		return false;
	}
	if( !IsAllowedPixelFilter( config.pixelFilterName ) ) {
		outError = "hyperspectral_radiometric_rasterizer: negative-lobe or unsupported pixel filter '" +
			config.pixelFilterName + "' is refused in raw radiometric mode (allowed: box, triangle, gaussian)";
		return false;
	}

	if( !IsSupportedObservable( config.outputObservable ) ) {
		outError = "hyperspectral_radiometric_rasterizer: unsupported output_observable '" +
			config.outputObservable + "' (allowed: radiance_density, band_integrated, band_average, sensor_energy, sensor_photon)";
		return false;
	}
	const std::string obsMode = CanonicalObservable( config.outputObservable );
	if( obsMode != "radiance_density" && outWavelengths.size() < 2 ) {
		outError = "hyperspectral_radiometric_rasterizer: output_observable '" + obsMode +
			"' requires at least 2 wavelength nodes for quadrature";
		return false;
	}
	if( obsMode == "sensor_energy" || obsMode == "sensor_photon" ) {
		if( config.sensorResponse.empty() ) {
			outError = "hyperspectral_radiometric_rasterizer: output_observable '" + obsMode +
				"' requires a non-empty sensor_response curve";
			return false;
		}
		double prevNm = 0.0;
		bool anyPositive = false;
		for( const auto& pt : config.sensorResponse ) {
			if( !std::isfinite( pt.first ) || pt.first <= prevNm ||
				!std::isfinite( pt.second ) || pt.second < 0.0 )
			{
				outError = "hyperspectral_radiometric_rasterizer: sensor_response must have strictly increasing finite wavelengths > 0 and finite weights >= 0";
				return false;
			}
			if( pt.second > 0.0 ) {
				anyPositive = true;
			}
			prevNm = pt.first;
		}
		if( !anyPositive ) {
			outError = "hyperspectral_radiometric_rasterizer: sensor_response must have at least one strictly positive weight";
			return false;
		}
		if( config.sensorResponse.front().first > outWavelengths.front() ||
			config.sensorResponse.back().first < outWavelengths.back() )
		{
			outError = "hyperspectral_radiometric_rasterizer: sensor_response does not cover the full sweep band";
			return false;
		}
	} else if( !config.sensorResponse.empty() ) {
		outError = "hyperspectral_radiometric_rasterizer: sensor_response is only valid with output_observable 'sensor_energy' or 'sensor_photon'";
		return false;
	}

	const ICamera* pCamera = pScene.GetCamera();
	const IFilm* pFilm = pScene.GetFilm();
	if( !pCamera || !pFilm || pFilm->GetWidth() == 0 || pFilm->GetHeight() == 0 ) {
		outError = "hyperspectral_radiometric_rasterizer: scene requires a valid camera and non-empty film";
		return false;
	}

	if( !BlackBodyPainter::ValidateSceneEmission(pScene,config.allowRGBUpliftSources,outError) )
		return false;

	// HyLIoS wavelength band coverage preflight.
	if( const ObjectManager* pObjMgr = dynamic_cast<const ObjectManager*>( pScene.GetObjects() ) ) {
		std::string offender;
		if( !pObjMgr->SceneCoversHyLIoSWavelengths( outWavelengths.front(), outWavelengths.back(), &offender ) ) {
			char buf[256];
			std::snprintf( buf, sizeof( buf ),
				"hyperspectral_radiometric_rasterizer: HyLIoS material on object '%s' does not cover sweep band [%.2f, %.2f] nm",
				offender.c_str(), outWavelengths.front(), outWavelengths.back() );
			outError = buf;
			return false;
		}
		if( pObjMgr->SceneHasSmoothNonlocalHyLIoS( &offender ) &&
			pScene.GetLights() && !pScene.GetLights()->getLights().empty() )
		{
			outError = "hyperspectral_radiometric_rasterizer: smooth (boundary_roughness == 0) nonlocal HyLIoS material on object '" +
				offender + "' cannot perform boundary-event NEE against delta lights";
			return false;
		}
	}

	// Physical spectral source preflight (unless explicitly overridden).
	if( !config.allowRGBUpliftSources ) {
		if( const ILightManager* pLightMgr = pScene.GetLights() ) {
			const ILightManager::LightsList& lights = pLightMgr->getLights();
			for( const ILightPriv* pLight : lights ) {
				if( !pLight ) continue;
				bool hasPhysical = false;
				if( const PointLight* pl = dynamic_cast<const PointLight*>( pLight ) ) {
					hasPhysical = ( pl->GetPhysicalSpectrum() != nullptr );
				} else if( const SpotLight* sl = dynamic_cast<const SpotLight*>( pLight ) ) {
					hasPhysical = ( sl->GetPhysicalSpectrum() != nullptr );
				} else if( const DirectionalLight* dl = dynamic_cast<const DirectionalLight*>( pLight ) ) {
					hasPhysical = ( dl->GetPhysicalSpectrum() != nullptr );
				}
				if( !hasPhysical ) {
					outError = "hyperspectral_radiometric_rasterizer: non-physical / RGB-uplifted delta light refused "
						"(use physical_point_omni_light, physical_point_spot_light, physical_directional_light, or set allow_rgb_uplift_sources TRUE)";
					return false;
				}
			}
		}

		// Strict environment / sky preflight: refuse RGB-uplifted environment maps
		// and out-of-band visible-only physical sky models.
		if( const IRadianceMap* pEnv = pScene.GetGlobalRadianceMap() ) {
			if( dynamic_cast<const HosekWilkieSpectralRadianceMap*>( pEnv ) ) {
				if( outWavelengths.front() < 380.0 || outWavelengths.back() > 780.0 ) {
					char buf[256];
					std::snprintf( buf, sizeof( buf ),
						"hyperspectral_radiometric_rasterizer: Hosek-Wilkie spectral sky covers [380, 780] nm; "
						"sweep band [%.2f, %.2f] nm extends outside supported sky range "
						"(narrow the sweep or set allow_rgb_uplift_sources TRUE)",
						outWavelengths.front(), outWavelengths.back() );
					outError = buf;
					return false;
				}
			} else if( const RadianceMap* pRadMap = dynamic_cast<const RadianceMap*>( pEnv ) ) {
				const IPainter& envPainter = pRadMap->GetPainter();
				if( const SpectralColorPainter* pSpec = dynamic_cast<const SpectralColorPainter*>( &envPainter ) ) {
					const SpectralPacket& pkt = pSpec->GetSpectralPacket();
					if( pkt.NumBins() == 0 ||
						outWavelengths.front() < static_cast<double>( pkt.minLambda() ) ||
						outWavelengths.back() > static_cast<double>( pkt.maxLambda() ) )
					{
						char buf[256];
						std::snprintf( buf, sizeof( buf ),
							"hyperspectral_radiometric_rasterizer: spectral_painter environment does not cover sweep band [%.2f, %.2f] nm",
							outWavelengths.front(), outWavelengths.back() );
						outError = buf;
						return false;
					}
				} else if( const BlackBodyPainter* pBB = dynamic_cast<const BlackBodyPainter*>( &envPainter ) ) {
					if( pBB->IsNormalized() ) {
						outError = "hyperspectral_radiometric_rasterizer: peak-normalized blackbody_painter environment is refused in strict radiometric mode "
							"(set normalize FALSE or allow_rgb_uplift_sources TRUE)";
						return false;
					}
				} else if( dynamic_cast<const Function1DSpectralPainter*>( &envPainter ) == nullptr ) {
					outError = "hyperspectral_radiometric_rasterizer: RGB-uplifted environment radiance map refused "
						"(use spectral_painter, unnormalized blackbody_painter, hosek_wilkie_sky within [380, 780] nm, or set allow_rgb_uplift_sources TRUE)";
					return false;
				}
			} else {
				outError = "hyperspectral_radiometric_rasterizer: unrecognized environment radiance map refused in strict mode "
					"(set allow_rgb_uplift_sources TRUE to override)";
				return false;
			}
		}
	}

	return true;
}

void HyperspectralRadiometricRasterizer::AttachToScene( const IScene* pScene )
{
	if( pCaster ) {
		pCaster->AttachScene( pScene );
	}
}

void HyperspectralRadiometricRasterizer::DetachFromScene( const IScene* )
{
	if( pCaster ) {
		pCaster->AttachScene( 0 );
	}
}

unsigned int HyperspectralRadiometricRasterizer::PredictTimeToRasterizeScene(
	const IScene&,
	const ISampling2D&,
	unsigned int* pActualTime
	) const
{
	if( pActualTime ) {
		*pActualTime = 0;
	}
	return 0;
}

// Runs the full hyperspectral sweep: restores or creates per-band RadiometricFilm,
// integrates monochromatic paths with deterministic Owen-scrambled Sobol seeds,
// persists checkpoints/EXRs, computes optional quadrature observables, and writes manifest.
void HyperspectralRadiometricRasterizer::RasterizeScene(
	const IScene& pScene,
	const Rect*,
	IRasterizeSequence*
	) const
{
	lastCompleted = false;
	lastError.clear();
	if(!BeginFireMetadataLease(pScene,FireRenderPreflightAuthorization::Render))return;
	struct Lease {const HyperspectralRadiometricRasterizer* raster;~Lease(){raster->EndFireMetadataLease();}} lease{this};
	lastSnapshots.clear();
	lastManifestPath.clear();
	lastDerivedObservable.clear();
	lastDerivedObservablePath.clear();

	std::vector<double> wavelengths;
	if( !ValidateSceneAndConfig( pScene, wavelengths, lastError ) ) {
		GlobalLog()->PrintEx( eLog_Error, "%s", lastError.c_str() );
		return;
	}

	// Build immutable SpectralSourceDomain from the sweep wavelengths and
	// attach it to RayCaster BEFORE AttachScene so LightSampler / EnvironmentSampler
	// build their proposal tables over the exact sweep domain.
	try {
		std::vector<SpectralSourceDomain::Node> nodes;
		nodes.reserve( wavelengths.size() );
		for( double nm : wavelengths ) {
			nodes.push_back( SpectralSourceDomain::Node{ nm, 1.0 } );
		}
		std::shared_ptr<const SpectralSourceDomain> domain = SpectralSourceDomain::Create( nodes );
		if( RayCaster* pConcreteCaster = dynamic_cast<RayCaster*>( pCaster ) ) {
			pConcreteCaster->SetSpectralSourceDomain( domain );
		}
	} catch( const std::exception& ex ) {
		lastError = std::string( "hyperspectral_radiometric_rasterizer: failed to create SpectralSourceDomain: " ) + ex.what();
		GlobalLog()->PrintEx( eLog_Error, "%s", lastError.c_str() );
		return;
	}

	pScene.GetObjects()->PrepareForRendering();
	pCaster->AttachScene( &pScene );

	const ICamera* pCamera = pScene.GetCamera();
	const IFilm* pFilm = pScene.GetFilm();
	const std::uint32_t width  = static_cast<std::uint32_t>( pFilm->GetWidth() );
	const std::uint32_t height = static_cast<std::uint32_t>( pFilm->GetHeight() );
	const double pixelAR       = static_cast<double>( pFilm->GetPixelAR() );
	const IRadianceMap* pEnv   = pScene.GetGlobalRadianceMap();

	static const char* kSeedAlgorithm = "sobol_owen_pixel_index_v1";

	struct ManifestEntry
	{
		double nm;
		std::string exrPath;
		std::string status;
		std::uint64_t targetSamples;
	};
	std::vector<ManifestEntry> manifestEntries;
	manifestEntries.reserve( wavelengths.size() );

	const std::string sceneFingerprint = ComputeSceneFingerprintHex( pScene, wavelengths );

	bool cancelled = false;

	for( std::size_t wlIdx = 0; wlIdx < wavelengths.size(); ++wlIdx ) {
		if(!ValidateFireMetadataLease(pScene))return;
		const double nm = wavelengths[wlIdx];
		const std::string wlTag = FormatWavelengthTag( nm );
		const std::string exrPath = config.outputPrefix + "_" + wlTag + ".exr";
		const std::string ckptPath = config.checkpointPrefix.empty()
			? std::string()
			: ( config.checkpointPrefix + "_" + wlTag + ".rcp" );

		RISECBOR64::Bytes provBytes;
		if( !BuildProvenanceCBOR( nm, width, height, config.samplesPerPixel, config.seed,
				wavelengths, config.allowRGBUpliftSources, sceneFingerprint, fireMetadata, provBytes, lastError ) )
		{
			GlobalLog()->PrintEx( eLog_Error, "HyperspectralRadiometricRasterizer:: provenance encode failed: %s", lastError.c_str() );
			return;
		}

		RadiometricIdentity ident;
		ident.width            = width;
		ident.height           = height;
		ident.wavelengthNM     = nm;
		ident.pixelAspectRatio = pixelAR;
		ident.targetSamples    = config.samplesPerPixel;
		ident.seed             = config.seed;
		ident.seedAlgorithm    = kSeedAlgorithm;
		ident.provenance       = std::move( provBytes );

		std::unique_ptr<RadiometricFilm> film;
		if( !ckptPath.empty() && std::filesystem::exists( ckptPath ) ) {
			RadiometricSnapshot loaded;
			if( !LoadRadiometricCheckpoint( ckptPath, ident, loaded, lastError, config.limits ) ) {
				GlobalLog()->PrintEx( eLog_Error, "HyperspectralRadiometricRasterizer:: checkpoint load failed (%s): %s",
					ckptPath.c_str(), lastError.c_str() );
				return;
			}
			film = RadiometricFilm::Restore( loaded, lastError, config.limits );
			if( !film ) {
				GlobalLog()->PrintEx( eLog_Error, "HyperspectralRadiometricRasterizer:: film restore failed: %s", lastError.c_str() );
				return;
			}
			if( loaded.status == RadiometricStatus::Cancelled ) {
				if( !film->Resume( ident, lastError ) ) {
					GlobalLog()->PrintEx( eLog_Error, "HyperspectralRadiometricRasterizer:: film resume failed: %s", lastError.c_str() );
					return;
				}
			}
		} else {
			film = RadiometricFilm::Create( ident, lastError, config.limits );
			if( !film ) {
				GlobalLog()->PrintEx( eLog_Error, "HyperspectralRadiometricRasterizer:: film create failed: %s", lastError.c_str() );
				return;
			}
		}

		// Snapshot initial per-pixel nextSampleIndex for resumption.
		const RadiometricSnapshot startSnap = film->Snapshot();
		std::atomic<bool> failed( false );
		std::atomic<bool> cancelFlag( false );
		std::mutex errMutex;
		std::string workerError;

		const std::uint64_t totalPixels = static_cast<std::uint64_t>( width ) * static_cast<std::uint64_t>( height );

		auto renderPixel = [&]( const std::uint64_t pIdx ) {
			if( failed.load( std::memory_order_relaxed ) || cancelFlag.load( std::memory_order_relaxed ) ) {
				return;
			}
			const std::uint32_t y = static_cast<std::uint32_t>( pIdx / width );
			const std::uint32_t x = static_cast<std::uint32_t>( pIdx % width );
			const std::uint64_t startSample = startSnap.pixels[pIdx].nextSampleIndex;
			if( startSample >= config.samplesPerPixel ) {
				return;
			}

			const std::uint64_t key = SplitMix64(
				config.seed ^
				( static_cast<std::uint64_t>( wlIdx + 1 ) * 0x9e3779b97f4a7c15ULL ) ^
				( static_cast<std::uint64_t>( y ) << 20 ) ^
				static_cast<std::uint64_t>( x ) );
			const std::uint32_t pixelSeed = static_cast<std::uint32_t>( key ^ ( key >> 32 ) );

			for( std::uint64_t s = startSample; s < config.samplesPerPixel; ++s ) {
				if( failed.load( std::memory_order_relaxed ) || cancelFlag.load( std::memory_order_relaxed ) ) {
					return;
				}

				SobolSampler sampler( static_cast<unsigned int>( s ), pixelSeed );
				RandomNumberGenerator rng( pixelSeed ^ static_cast<unsigned int>( s * 2654435761u ) );
				RuntimeContext rc( rng, RuntimeContext::PASS_NORMAL, false );

				// Box-filter pixel sample: uniform jitter in [x, x+1) x [y, y+1).
				const Point2 jitter = sampler.Get2D();
				const Point2 ptScreen(
					static_cast<Scalar>( x ) + jitter.x,
					static_cast<Scalar>( height - 1 - y ) + jitter.y );

				Ray ray;
				double sampleL = 0.0;
				if( pCamera->GenerateRay( rc, ray, ptScreen ) ) {
					RasterizerState rast = { x, y };
					const Scalar L = pIntegrator->IntegrateRayNM(
						rc, rast, ray, static_cast<Scalar>( nm ), pScene, *pCaster, sampler, pEnv );
					sampleL = static_cast<double>( L );
				}

				std::string commitErr;
				if( !film->Commit( x, y, s, sampleL, commitErr ) ) {
					failed.store( true, std::memory_order_relaxed );
					std::lock_guard<std::mutex> lk( errMutex );
					if( workerError.empty() ) {
						workerError = commitErr;
					}
					return;
				}
			}
		};

		// Process row-by-row so progress / cancel can be checked cleanly between rows.
		for( std::uint32_t y = 0; y < height; ++y ) {
			if( pProgressFunc && !pProgressFunc->Progress(
					static_cast<double>( wlIdx * height + y ),
					static_cast<double>( wavelengths.size() * height ) ) )
			{
				cancelFlag.store( true, std::memory_order_relaxed );
				cancelled = true;
				break;
			}
			const std::uint64_t rowBase = static_cast<std::uint64_t>( y ) * width;
			GlobalThreadPool().ParallelFor( static_cast<unsigned int>( width ), [&]( const unsigned int x ) {
				renderPixel( rowBase + x );
			} );
			if( failed.load( std::memory_order_relaxed ) ) {
				break;
			}
		}

		if( failed.load( std::memory_order_relaxed ) ) {
			lastError = workerError.empty() ? "radiometric pixel commit failed" : workerError;
			GlobalLog()->PrintEx( eLog_Error, "HyperspectralRadiometricRasterizer:: %s", lastError.c_str() );
			return;
		}

		if(!ValidateFireMetadataLease(pScene))return;
		if( cancelled ) {
			film->Cancel();
			const RadiometricSnapshot snap = film->Snapshot();
			if( !ckptPath.empty() ) {
				std::string ckptErr;
				if( !SaveRadiometricCheckpoint( ckptPath, snap, ckptErr, config.limits ) ) {
					GlobalLog()->PrintEx( eLog_Warning, "HyperspectralRadiometricRasterizer:: failed to save cancel checkpoint: %s", ckptErr.c_str() );
				}
			}
			lastSnapshots.push_back( snap );
			return;
		}

		const RadiometricSnapshot snap = film->Snapshot();
		if( snap.status != RadiometricStatus::Complete ) {
			lastError = "hyperspectral_radiometric_rasterizer: wavelength sweep did not reach Complete state";
			GlobalLog()->PrintEx( eLog_Error, "%s", lastError.c_str() );
			return;
		}

		if( !ckptPath.empty() ) {
			if( !SaveRadiometricCheckpoint( ckptPath, snap, lastError, config.limits ) ) {
				GlobalLog()->PrintEx( eLog_Error, "HyperspectralRadiometricRasterizer:: checkpoint save failed: %s", lastError.c_str() );
				return;
			}
		}

		if( !WriteRadiometricEXR( exrPath, snap, lastError, config.limits ) ) {
			GlobalLog()->PrintEx( eLog_Error, "HyperspectralRadiometricRasterizer:: EXR write failed (%s): %s",
				exrPath.c_str(), lastError.c_str() );
			return;
		}

		manifestEntries.push_back( ManifestEntry{ nm, exrPath, "complete", config.samplesPerPixel } );
		lastSnapshots.push_back( snap );
		(void)totalPixels;
	}

	// Compute and publish derived observable (band_integrated / band_average /
	// sensor_energy / sensor_photon) when requested.  Never CIE Y normalized.
	const std::string obsMode = CanonicalObservable( config.outputObservable );
	const std::string obsUnits = ObservableUnits( obsMode );
	static constexpr double kPlanckH = 6.62607015e-34;     // J * s (exact SI)
	static constexpr double kSpeedC  = 2.99792458e8;       // m / s (exact SI)
	static constexpr double kHC_Jm   = kPlanckH * kSpeedC; // J * m

	if( obsMode != "radiance_density" ) {
		const std::size_t nPx = static_cast<std::size_t>( width ) * static_cast<std::size_t>( height );
		const std::size_t nWl = wavelengths.size();
		std::vector<double> nodeWeight( nWl, 1.0 );
		for( std::size_t k = 0; k < nWl; ++k ) {
			if( obsMode == "sensor_energy" ) {
				nodeWeight[k] = EvalSensorResponse( config.sensorResponse, wavelengths[k] );
			} else if( obsMode == "sensor_photon" ) {
				const double lambdaMetres = wavelengths[k] * 1e-9;
				nodeWeight[k] = ( lambdaMetres / kHC_Jm ) * EvalSensorResponse( config.sensorResponse, wavelengths[k] );
			}
		}
		const double bandSpan = wavelengths.back() - wavelengths.front();
		std::vector<double> derived( nPx, 0.0 );
		for( std::size_t k = 0; k + 1 < nWl; ++k ) {
			const double dLambda = wavelengths[k + 1] - wavelengths[k];
			const double halfDl = 0.5 * dLambda;
			const double w0 = nodeWeight[k];
			const double w1 = nodeWeight[k + 1];
			const auto& px0 = lastSnapshots[k].pixels;
			const auto& px1 = lastSnapshots[k + 1].pixels;
			for( std::size_t p = 0; p < nPx; ++p ) {
				derived[p] += halfDl * ( px0[p].mean * w0 + px1[p].mean * w1 );
			}
		}
		if( obsMode == "band_average" ) {
			for( double& v : derived ) {
				v /= bandSpan;
			}
		}

		const std::string derivedExrPath = config.outputPrefix + "_" + obsMode + ".exr";
		if( !WriteDerivedObservableEXR(
				derivedExrPath, width, height, pixelAR, derived,
				obsMode, obsUnits, wavelengths, config.samplesPerPixel, config.seed, kHC_Jm, lastError ) )
		{
			GlobalLog()->PrintEx( eLog_Error, "HyperspectralRadiometricRasterizer:: derived EXR write failed (%s): %s",
				derivedExrPath.c_str(), lastError.c_str() );
			return;
		}
		lastDerivedObservable = std::move( derived );
		lastDerivedObservablePath = derivedExrPath;
	}

	if(!ValidateFireMetadataLease(pScene))return;
	// Emit atomic JSON sweep manifest.
	{
		using J = RISE::Agent::JsonValue;
		J root = J::MakeObject();
		root.set( "schema_version", J::MakeNumber( 1 ) );
		root.set( "rasterizer", J::MakeString( "hyperspectral_radiometric_v1" ) );
		root.set( "width", J::MakeNumber( static_cast<double>( width ) ) );
		root.set( "height", J::MakeNumber( static_cast<double>( height ) ) );
		root.set( "pixel_aspect_ratio", J::MakeNumber( pixelAR ) );
		root.set( "samples_per_pixel", J::MakeNumber( static_cast<double>( config.samplesPerPixel ) ) );
		root.set( "seed", J::MakeNumber( static_cast<double>( config.seed ) ) );
		root.set( "seed_algorithm", J::MakeString( kSeedAlgorithm ) );
		root.set( "units", J::MakeString( "W m^-2 sr^-1 nm^-1" ) );
		root.set( "output_observable", J::MakeString( obsMode ) );
		root.set( "allow_rgb_uplift_sources", J::MakeBool( config.allowRGBUpliftSources ) );
		if(!fireMetadata.renderFidelityStatus.empty()) {
			RISECBOR64::Value fire;RISECBOR64::Bytes bytes;
			if(!EncodeFireMetadata(fireMetadata,fire,lastError)||!RISECBOR64::Encode(fire,bytes,&lastError))return;
			std::string hex;hex.reserve(bytes.size()*2);static const char digits[]="0123456789abcdef";
			for(auto byte:bytes){hex+=digits[byte>>4];hex+=digits[byte&15];}
			root.set("fire_fidelity",J::MakeString(fireMetadata.renderFidelityStatus));
			root.set("fire_provenance_cbor_hex",J::MakeString(hex));
			root.set("fire_provenance_sha256",J::MakeString(RISECBOR64::SHA256Hex(bytes)));
		}

		if( obsMode != "radiance_density" ) {
			J drv = J::MakeObject();
			drv.set( "observable", J::MakeString( obsMode ) );
			drv.set( "units", J::MakeString( obsUnits ) );
			drv.set( "exr_path", J::MakeString( lastDerivedObservablePath ) );
			drv.set( "quadrature", J::MakeString( "composite_trapezoidal_v1" ) );
			if( obsMode == "sensor_photon" ) {
				drv.set( "photon_conversion_hc_J_m", J::MakeNumber( kHC_Jm ) );
			}
			root.set( "derived_observable", drv );
		}

		J bands = J::MakeArray();
		for( const ManifestEntry& e : manifestEntries ) {
			J b = J::MakeObject();
			b.set( "wavelength_nm", J::MakeNumber( e.nm ) );
			b.set( "exr_path", J::MakeString( e.exrPath ) );
			b.set( "status", J::MakeString( e.status ) );
			b.set( "samples_per_pixel", J::MakeNumber( static_cast<double>( e.targetSamples ) ) );
			bands.push_back( b );
		}
		root.set( "bands", bands );

		const std::string manifestPath = config.outputPrefix + "_manifest.json";
		const std::string jsonText = RISE::Agent::JsonSerialize( root ) + "\n";
		if( !WriteTextFileAtomic( manifestPath, jsonText, lastError ) ) {
			GlobalLog()->PrintEx( eLog_Error, "HyperspectralRadiometricRasterizer:: manifest write failed: %s", lastError.c_str() );
			return;
		}
		lastManifestPath = manifestPath;
	}

	lastCompleted = true;
}

void HyperspectralRadiometricRasterizer::RasterizeSceneAnimation(
	const IScene&,
	const Scalar,
	const Scalar,
	const unsigned int,
	const bool,
	const bool,
	const Rect*,
	const unsigned int*,
	IRasterizeSequence*
	) const
{
	lastCompleted = false;
	lastError = "hyperspectral_radiometric_rasterizer: animation sweeps are not supported; render individual frames";
	GlobalLog()->PrintEx( eLog_Error, "%s", lastError.c_str() );
}

bool HyperspectralRadiometricRasterizer::SupportsFireMediaTransport(const IScene& scene) const
{
 std::vector<double> wavelengths;std::string error;
 return ValidateSceneAndConfig(scene,wavelengths,error);
}
bool HyperspectralRadiometricRasterizer::SetPreparedFireMetadata(const FrameStoreOutput::Metadata& metadata) const
{
 std::lock_guard<std::mutex> lock(mFireRenderPreflightMutex);
 if(fireMetadataLeased)return false;
 std::string error;
 if(!metadata.renderFidelityStatus.empty()&&!FrameStoreOutput::ValidateFireOutputMetadata(metadata,error)){lastError=error;GlobalLog()->PrintEx(eLog_Error,"hyperspectral fire metadata refused: %s",error.c_str());return false;}
 fireMetadata=metadata;return true;
}
FrameStoreOutput::Metadata HyperspectralRadiometricRasterizer::PreparedFireMetadata() const
{
 std::lock_guard<std::mutex> lock(mFireRenderPreflightMutex);return fireMetadata;
}
void HyperspectralRadiometricRasterizer::ClearFireAuthorization() const
{
 std::lock_guard<std::mutex> lock(mFireRenderPreflightMutex);
 fireAuthorization=FireRenderPreflightAuthorization::None;fireAuthorizedScene=nullptr;
}
bool HyperspectralRadiometricRasterizer::AuthorizeFireMetadata(const IScene& scene,FireRenderPreflightAuthorization authorization) const
{
 const auto binding=FireBinding(scene);
 if(binding.empty()||!SupportsFireMediaTransport(scene))return false;
 std::function<bool()> validator;
 {
  std::lock_guard<std::mutex> lock(mFireRenderPreflightMutex);
  if(fireMetadataLeased)return false;
  std::string error;
  if(authorization==FireRenderPreflightAuthorization::Render&&
     !FrameStoreOutput::ValidateFireOutputMetadata(fireMetadata,error))return false;
  validator=mFireRenderStateValidator;
 }
 if(authorization==FireRenderPreflightAuthorization::Render&&(!validator||!validator()))return false;
 std::lock_guard<std::mutex> lock(mFireRenderPreflightMutex);
 fireAuthorizedScene=&scene;fireAuthorization=authorization;fireBinding=binding;return true;
}
bool HyperspectralRadiometricRasterizer::BeginFireMetadataLease(const IScene& scene,FireRenderPreflightAuthorization authorization) const
{
 const auto binding=FireBinding(scene);
 {
  std::lock_guard<std::mutex> lock(mFireRenderPreflightMutex);
  if(fireMetadataLeased){lastError="hyperspectral fire output is already leased";return false;}
  if(binding.empty()) {
   fireAuthorization=FireRenderPreflightAuthorization::None;fireAuthorizedScene=nullptr;
   fireMetadata=FrameStoreOutput::Metadata();return true;
  }
  const bool authorized=fireAuthorizedScene==&scene&&fireAuthorization==authorization&&fireBinding==binding&&!fireMetadataLeased;
  fireAuthorization=FireRenderPreflightAuthorization::None;fireAuthorizedScene=nullptr;
  if(!authorized){lastError="output_provenance_unavailable: hyperspectral fire render requires Job preflight";return false;}
  fireMetadataLeased=true;
 }
 if(authorization==FireRenderPreflightAuthorization::Prediction)return true;
 if(ValidateFireMetadataLease(scene))return true;
 EndFireMetadataLease();return false;
}
bool HyperspectralRadiometricRasterizer::ValidateFireMetadataLease(const IScene& scene) const
{
 std::function<bool()> validator;
 {
  std::lock_guard<std::mutex> lock(mFireRenderPreflightMutex);
  if(!fireMetadataLeased)return FireBinding(scene).empty();
  std::string error;
  if(fireBinding!=FireBinding(scene)||!FrameStoreOutput::ValidateFireOutputMetadata(fireMetadata,error)) {
   lastError="output_provenance_unavailable: hyperspectral fire binding changed";return false;
  }
  validator=mFireRenderStateValidator;
 }
 if(validator&&validator())return true;
 lastError="output_provenance_unavailable: hyperspectral resolved configuration changed";return false;
}
void HyperspectralRadiometricRasterizer::EndFireMetadataLease() const
{
 std::lock_guard<std::mutex> lock(mFireRenderPreflightMutex);fireMetadataLeased=false;
}
bool HyperspectralRadiometricRasterizer::PrepareInputs(const IScene& scene,Scalar nominal,const Rect* crop,IRenderPreparationController& controller) const
{
 if(!pCaster||!std::isfinite(nominal))return false;
 {
  struct Mutation {Mutation(){Transformable::BeginPreparedInternalMutation();}~Mutation(){Transformable::EndPreparedInternalMutation();}} mutation;
  if(scene.GetAnimator())scene.GetAnimator()->EvaluateAtTime(nominal);
  scene.SetSceneTimeForPreview(nominal);
 }
 if(!controller.PrepareMediaForRender(ComputePathTimeSupport(scene,nominal,crop,2u),lastError))return false;
 if(scene.GetObjects())scene.GetObjects()->InvalidateSpatialStructure();
 pCaster->InvalidateLightSamplers();
 return controller.AcquireRenderFreeze(lastError);
}
unsigned int HyperspectralRadiometricRasterizer::PredictTimeToRasterizeScenePrepared(const IScene& scene,const ISampling2D& sampling,unsigned int* actual,Scalar nominal,IRenderPreparationController& controller) const
{
 if(!PrepareInputs(scene,nominal,nullptr,controller))return 0xFFFFFFFFu;
 struct Lease {IRenderPreparationController& controller;~Lease(){std::string ignored;controller.ReleaseRenderFreeze(ignored);}} lease{controller};
 if(!BeginFireMetadataLease(scene,FireRenderPreflightAuthorization::Prediction))return 0xFFFFFFFFu;
 const auto result=PredictTimeToRasterizeScene(scene,sampling,actual);EndFireMetadataLease();return result;
}
void HyperspectralRadiometricRasterizer::RasterizeScenePrepared(const IScene& scene,Scalar nominal,IRenderPreparationController& controller,const Rect* crop,IRasterizeSequence* sequence) const
{
 lastCompleted=false;
 if(!PrepareInputs(scene,nominal,crop,controller))return;
 struct Lease {IRenderPreparationController& controller;bool active=true;~Lease(){if(active){std::string ignored;controller.ReleaseRenderFreeze(ignored);}}} lease{controller};
 RasterizeScene(scene,crop,sequence);
 lease.active=false;if(!controller.ReleaseRenderFreeze(lastError))lastCompleted=false;
}
void HyperspectralRadiometricRasterizer::RasterizeSceneAnimationPrepared(const IScene& scene,Scalar start,Scalar end,unsigned int frames,bool fields,bool invert,IRenderPreparationController&,const Rect* crop,const unsigned int* selected,IRasterizeSequence* sequence) const
{
 // The dedicated sweep has one output prefix and no animation publication
 // contract. Preserve its explicit legacy refusal rather than overwrite bands.
 RasterizeSceneAnimation(scene,start,end,frames,fields,invert,crop,selected,sequence);
}
