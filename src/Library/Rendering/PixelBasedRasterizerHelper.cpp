//////////////////////////////////////////////////////////////////////
//
//  PixelBasedRasterizerHelper.cpp - Implements the basic
//    PixelBasedRasterizerHelper helper class
//
//  Author: Aravind Krishnaswamy
//  Date of Birth: June 19, 2003
//  Tabs: 4
//  Comments:
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "../Utilities/ExpressionMemo.h"
#include "PixelBasedRasterizerHelper.h"
#include <algorithm>
#include <atomic>
#include <cstring>
#include <vector>
#include "../Utilities/RTime.h"
#include "../Utilities/Profiling.h"
#include "../RasterImages/RasterImage.h"
#include "RasterizeDispatchers.h"
#include "ThreadLocalSplatBuffer.h"
#include "../Utilities/ThreadPool.h"
#include "AdaptiveTileSizer.h"
#include "PreviewScheduler.h"
#include <chrono>
#include <exception>

#include "ScanlineRasterizeSequence.h"
#include "BlockRasterizeSequence.h"
#include "HilbertRasterizeSequence.h"
#include "MortonRasterizeSequence.h"
#include "ProgressiveFilm.h"
#include "../Utilities/SobolSampler.h"
#include "../RISE_API.h"
#include "../Interfaces/IScenePriv.h"
#include "../Scene.h"
#include "../Utilities/RenderParallelScope.h"
#include "../Utilities/RISECBOR64.h"
#include "../Utilities/Transformable.h"
#include "../Cameras/PinholeCamera.h"
#include "../Cameras/ThinLensCamera.h"
#include "../Cameras/FisheyeCamera.h"
#include "../Cameras/OrthographicCamera.h"

#include "FrameStore.h"  // L6c — needed unconditionally by AcquireRenderImage
#include "AOVBuffers.h"
#ifdef RISE_ENABLE_OIDN
#include "OIDNDenoiser.h"
#endif

using namespace RISE;
using namespace RISE::Implementation;

namespace
{
	thread_local unsigned int gPreparedRenderDepth = 0u;

	class PreparedInvocationScope
	{
	public:
		PreparedInvocationScope() { ++gPreparedRenderDepth; }
		~PreparedInvocationScope() { --gPreparedRenderDepth; }
	};
}

PixelBasedRasterizerHelper::PreparedProbeScope::PreparedProbeScope()
{
	++gPreparedRenderDepth;
}

PixelBasedRasterizerHelper::PreparedProbeScope::~PreparedProbeScope()
{
	--gPreparedRenderDepth;
}

namespace
{

	class PreparedInternalTransformScope
	{
	public:
		PreparedInternalTransformScope() { Transformable::BeginPreparedInternalMutation(); }
		~PreparedInternalTransformScope() { Transformable::EndPreparedInternalMutation(); }
	};

	void EvaluatePreparedAnimator( const IScene& scene, const Scalar time )
	{
		if( !scene.GetAnimator() ) return;
		PreparedInternalTransformScope scope;
		scene.GetAnimator()->EvaluateAtTime(time);
	}

	// The prepared (fire) path's nominal scene time.  SetSceneTimeForPreview
	// re-evaluates the animator at the time the render already posed the
	// scene to; that is the render's own nominal evaluation, so it takes the
	// internal capability rather than being refused by the freeze.
	void SetPreparedNominalSceneTime( const IScene& scene, const Scalar time )
	{
		PreparedInternalTransformScope scope;
		scene.SetSceneTimeForPreview(time);
	}

	bool PrepareAndFreeze(
		const IScene& scene, IRayCaster& caster, const Scalar nominal,
		const Rect* crop, const unsigned int field,
		IRenderPreparationController& controller )
	{
		EvaluatePreparedAnimator(scene,nominal);
		SetPreparedNominalSceneTime(scene,nominal);
		std::string error;
		if( !controller.PrepareMediaForRender(
			ComputePathTimeSupport(scene,nominal,crop,field),error) ) {
			GlobalLog()->PrintEx(eLog_Error,"prepared render rejected: %s",error.c_str());
			return false;
		}
		// Preparation can replace geometry and emission distributions. Drop
		// acceleration/light caches only after the new asset state is installed.
		if(scene.GetObjects())scene.GetObjects()->InvalidateSpatialStructure();
		if(const auto* concrete=dynamic_cast<const Scene*>(&scene))const_cast<Scene*>(concrete)->BumpLightTopologyGeneration();
		caster.InvalidateLightSamplers();
		if(!controller.AcquireRenderFreeze(error)) {
			GlobalLog()->PrintEx(eLog_Error,"prepared render rejected: %s",error.c_str());
			return false;
		}
		return true;
	}

	bool ReleasePreparedFreeze( IRenderPreparationController& controller )
	{
		std::string error;
		if( controller.ReleaseRenderFreeze(error) ) return true;
		GlobalLog()->PrintEx(eLog_Error,"prepared render freeze failed: %s",error.c_str());
		return false;
	}

	void SetRecordMember(
		RISECBOR64::Value::Members& members,
		const std::string& key,
		const RISECBOR64::Value& value )
	{
		for( auto& member : members ) {
			if( member.first == key ) {
				member.second = value;
				return;
			}
		}
		members.push_back(std::make_pair(key,value));
	}

}

void PixelBasedRasterizerHelper::PreparePoseForResolution(
	const IScene& scene, IRayCaster* caster, const Scalar nominal )
{
	EvaluatePreparedAnimator(scene,nominal);
	SetPreparedNominalSceneTime(scene,nominal);
	if(scene.GetObjects())scene.GetObjects()->InvalidateSpatialStructure();
	if(const auto* concrete=dynamic_cast<const Scene*>(&scene))const_cast<Scene*>(concrete)->BumpLightTopologyGeneration();
	if(caster) caster->InvalidateLightSamplers();
}

RenderTimeSupport RISE::ComputePathTimeSupport(
	const IScene& scene, const Scalar nominal, const Rect* crop,
	const unsigned int fieldParity )
{
	RenderTimeSupport result{nominal,nominal,nominal};
	const ICamera* camera = scene.GetCamera();
	const IFilm* film = scene.GetFilm();
	if( !camera || !film || film->GetWidth() == 0u || film->GetHeight() == 0u ) return result;
	const unsigned int width = film->GetWidth(), height = film->GetHeight();
	const unsigned int x0 = crop ? std::min(crop->left,width-1u) : 0u;
	const unsigned int x1 = crop ? std::min(crop->right,width-1u) : width-1u;
	unsigned int y0 = crop ? std::min(crop->top,height-1u) : 0u;
	unsigned int y1 = crop ? std::min(crop->bottom,height-1u) : height-1u;
	if( fieldParity < 2u ) {
		if( (y0&1u) != fieldParity ) ++y0;
		if( (y1&1u) != fieldParity && y1 ) --y1;
		if( y0 > y1 ) return result;
	}
	const double exposure = std::max(0.0,double(camera->GetExposureTime()));
	const double scan = double(camera->GetScanningRate());
	const double pixel = double(camera->GetPixelRate());
	double base = nominal-exposure*0.5;
	if( pixel != 0.0 ) base = nominal-double(height/2u)*scan-double(width/2u)*pixel;
	else if( scan != 0.0 ) base = nominal-double(height/2u)*scan;
	const double candidates[] = {
		base+scan*y0+pixel*x0,base+scan*y0+pixel*x1,
		base+scan*y1+pixel*x0,base+scan*y1+pixel*x1};
	const auto bounds = std::minmax_element(std::begin(candidates),std::end(candidates));
	result.open = *bounds.first;
	result.close = *bounds.second+exposure;
	if( result.open > result.close ) std::swap(result.open,result.close);
	return result;
}

bool PixelBasedRasterizerHelper::AppendEvaluatedCameraState(
		FrameStore* store,
		const ICamera& camera,
		const unsigned int frame,
		const Scalar time,
		const char* field )
	{
		if( !store ) return true;
		const FrameStoreOutput::Metadata metadata = store->Meta();
		if( metadata.renderFidelityStatus.empty() ) return true;
		RISECBOR64::Value record;
		std::string error;
		if( !RISECBOR64::DecodeCanonical(
			metadata.resolvedRenderConfigCoreV1,record,&error) ) {
			GlobalLog()->PrintEx(eLog_Error,
				"PixelBasedRasterizerHelper:: cannot decode resolved camera state: %s",
				error.c_str());
			return false;
		}
		const RISECBOR64::Value* cameraRecord = record.Find("camera");
		const RISECBOR64::Value* priorStates = record.Find("evaluated_camera_states");
		if( !cameraRecord || cameraRecord->GetType() != RISECBOR64::Value::Map ||
			!priorStates || priorStates->GetType() != RISECBOR64::Value::Array ) {
			GlobalLog()->PrintEx(eLog_Error,
				"PixelBasedRasterizerHelper:: resolved config has no camera-state surface");
			return false;
		}

		using RISECBOR64::Value;
		Value::Members currentCamera = cameraRecord->GetMap();
		const Point3 location = camera.GetLocation();
		SetRecordMember(currentCamera,"location",Value::ArrayValue({
			Value::Float(location.x),Value::Float(location.y),Value::Float(location.z) }));
		const Matrix4 matrix = camera.GetMatrix();
		const Scalar matrixValues[16] = {
			matrix._00,matrix._01,matrix._02,matrix._03,
			matrix._10,matrix._11,matrix._12,matrix._13,
			matrix._20,matrix._21,matrix._22,matrix._23,
			matrix._30,matrix._31,matrix._32,matrix._33 };
		Value::Values encodedMatrix;
		for( const Scalar value : matrixValues ) encodedMatrix.push_back(Value::Float(value));
		SetRecordMember(currentCamera,"matrix",Value::ArrayValue(encodedMatrix));
		SetRecordMember(currentCamera,"exposure_compensation_ev",
			Value::Float(camera.GetExposureCompensationEV()));
		SetRecordMember(currentCamera,"exposure_time",
			Value::Float(camera.GetExposureTime()));
		const CameraCommon* camCommon = dynamic_cast<const CameraCommon*>(&camera);
		SetRecordMember(currentCamera,"near_clip",
			Value::Float(camCommon ? camCommon->GetNearClip() : 0.0));
		SetRecordMember(currentCamera,"pixel_rate",
			Value::Float(camera.GetPixelRate()));
		SetRecordMember(currentCamera,"scanning_rate",
			Value::Float(camera.GetScanningRate()));
		if( typeid(camera) == typeid(PinholeCamera) ) {
			const PinholeCamera* pinhole = dynamic_cast<const PinholeCamera*>(&camera);
			SetRecordMember(currentCamera,"kind",Value::String("pinhole"));
			SetRecordMember(currentCamera,"projection",Value::MapValue({
				{ "fov_radians", Value::Float(pinhole->GetFovStored()) },
				{ "fstop", Value::Float(pinhole->GetFstop()) },
				{ "iso", Value::Float(pinhole->GetIsoStored()) }
			}));
		} else if( typeid(camera) == typeid(ThinLensCamera) ) {
			const ThinLensCamera* thin = dynamic_cast<const ThinLensCamera*>(&camera);
			SetRecordMember(currentCamera,"kind",Value::String("thin_lens"));
			SetRecordMember(currentCamera,"projection",Value::MapValue({
				{ "anamorphic_squeeze", Value::Float(thin->GetAnamorphicSqueeze()) },
				{ "aperture_blades", Value::Unsigned(thin->GetApertureBlades()) },
				{ "aperture_rotation", Value::Float(thin->GetApertureRotation()) },
				{ "focal_length_mm", Value::Float(thin->GetFocalLengthStored()) },
				{ "focus_distance_scene_units", Value::Float(thin->GetFocusDistanceStored()) },
				{ "fstop", Value::Float(thin->GetFstop()) },
				{ "iso", Value::Float(thin->GetIsoStored()) },
				{ "scene_unit_meters", Value::Float(thin->GetSceneUnitMeters()) },
				{ "sensor_size_mm", Value::Float(thin->GetSensorSize()) },
				{ "shift_x_mm", Value::Float(thin->GetShiftX()) },
				{ "shift_y_mm", Value::Float(thin->GetShiftY()) },
				{ "tilt_x_radians", Value::Float(thin->GetTiltX()) },
				{ "tilt_y_radians", Value::Float(thin->GetTiltY()) }
			}));
		} else if( typeid(camera) == typeid(FisheyeCamera) ) {
			const FisheyeCamera* fisheye = dynamic_cast<const FisheyeCamera*>(&camera);
			SetRecordMember(currentCamera,"kind",Value::String("fisheye"));
			SetRecordMember(currentCamera,"projection",Value::MapValue({
				{ "scale", Value::Float(fisheye->GetScaleStored()) }
			}));
		} else if( typeid(camera) == typeid(OrthographicCamera) ) {
			const OrthographicCamera* orthographic =
				dynamic_cast<const OrthographicCamera*>(&camera);
			SetRecordMember(currentCamera,"kind",Value::String("orthographic"));
			const Vector2 scale = orthographic->GetViewportScaleStored();
			SetRecordMember(currentCamera,"projection",Value::MapValue({
				{ "viewport_scale", Value::ArrayValue({
					Value::Float(scale.x),Value::Float(scale.y) }) }
			}));
		} else {
			GlobalLog()->PrintEx(eLog_Error,
				"PixelBasedRasterizerHelper:: animated camera is not canonically introspectable");
			return false;
		}
		const Value currentCameraValue = Value::MapValue(currentCamera);
		Value::Values states = priorStates->GetArray();
		states.push_back(Value::MapValue({
			{ "camera", currentCameraValue },
			{ "field", Value::String(field ? field : "both") },
			{ "frame_index", Value::Unsigned(frame) },
			{ "time", Value::Float(time) }
		}));
		Value::Members root = record.GetMap();
		SetRecordMember(root,"camera",currentCameraValue);
		SetRecordMember(root,"evaluated_camera_states",Value::ArrayValue(states));
		RISECBOR64::Bytes updated;
		if( !RISECBOR64::Encode(Value::MapValue(root),updated,&error) ) {
			GlobalLog()->PrintEx(eLog_Error,
				"PixelBasedRasterizerHelper:: cannot encode resolved camera state: %s",
				error.c_str());
			return false;
		}
		store->UpdateAnimatedFireMetadata(updated);
		return true;
	}

namespace RISE
{
	namespace Implementation
	{
		RISEPel ProgressivePixel::LoadPelPassInit() const
		{
			return RISEPel( 0, 0, 0 );
		}

		RISEPel ProgressivePixel::StorePelPassDelta( const RISEPel passDelta )
		{
			if( sampleIndex == 0 ) {
				colorSum = passDelta;
				return passDelta;
			}
			colorSum = colorSum + XYZPel( passDelta );
			return RISEPel( colorSum );
		}
	}
}

PixelBasedRasterizerHelper::PixelBasedRasterizerHelper(
	IRayCaster* pCaster_,
	RISE::Implementation::FrameStore* frameStore
	) :
  pCaster( pCaster_ ),
  pSampling( 0 ),
  pPixelFilter( 0 ),
  useZSobol( false ),
  pSamplingStashedByOverride( 0 ),
  pFilteredFilm( 0 ),
  pFilteredScratch( 0 ),
  mPersistentImage( 0 ),
  mPersistentW( 0 ),
  mPersistentH( 0 ),
  mProgressiveFilm( 0 ),
  mTotalProgressiveSPP( 0 ),
  mProgressBase( 0 ),
  mProgressWeight( 0 ),
  mProgressTotal( 0 ),
  mContinuingInterlacedFrame( false ),
  pAOVBuffers( 0 ),
  mLastRenderCompleted( true )
{
	if( pCaster ) {
		pCaster->addref();
	} else {
		GlobalLog()->PrintSourceError( "PixelBasedRasterizerHelper:: No RayCaster specified", __FILE__, __LINE__ );
	}
}

PixelBasedRasterizerHelper::~PixelBasedRasterizerHelper( )
{
	safe_release( pSampling );
	// Model-B F2 S3 fix round (P1): the stash owns a reference exactly
	// like `pSampling` does whenever it is non-null (transferred in by
	// SetSampleCountOverride(1), never a fresh addref) -- if a scene is
	// torn down while a 1-spp override is still in flight (no matching
	// restore ever ran), this is the only remaining owner and must
	// release it here, same as `pSampling` itself just above.
	safe_release( pSamplingStashedByOverride );
	safe_release( pPixelFilter );
	safe_release( pCaster );
	safe_release( pFilteredFilm );
	safe_release( pFilteredScratch );
	safe_release( mPersistentImage );
	delete pAOVBuffers;
}

void PixelBasedRasterizerHelper::PrepareRuntimeContext( RuntimeContext& rc ) const
{
	rc.pProgressiveFilm = mProgressiveFilm;
	rc.totalProgressiveSPP = mTotalProgressiveSPP;
	// Forward the rasterizer's prefilter mode into the per-thread
	// RuntimeContext so integrators that inline-accumulate AOVs know
	// whether to record at first hit (Fast) or first non-delta scatter
	// (Accurate).  Perception AOV capture is available independently of
	// OIDN, so preserve the requested semantic mode in no-OIDN builds too.
	// The field is harmless on integrators that don't read it.
	rc.aovPrefilterMode = mDenoisingPrefilter;
	rc.sampleSeedSalt = mSampleSeedSalt;
}

unsigned int PixelBasedRasterizerHelper::NextTileSeedBase() const
{
	if( !mDeterministicTileSeeds ) {
		return LockedLibcRand();
	}
	// Each dispatcher of the frame (progressive passes, training passes,
	// light passes) takes the next value of a sequence that restarts at
	// every frame from the frame's own seed: a pure function of the frame
	// and the call order on the (single) driving thread.
	mTileSeedState = DeriveSeed( mTileSeedState, 0x7E3A5u );
	return mTileSeedState;
}

void PixelBasedRasterizerHelper::PrepareAOVBuffers_( unsigned int width, unsigned int height ) const
{
#ifdef RISE_ENABLE_OIDN
	const bool denoiserAux = bDenoisingEnabled;
#else
	const bool denoiserAux = false;
#endif
	const AOVBuffers::Plan plan = MakeAOVPlan( mFrameStore, denoiserAux );
	if( !plan.Any() ) {
		delete pAOVBuffers;
		pAOVBuffers = 0;
		return;
	}
	if( !pAOVBuffers ) pAOVBuffers = new AOVBuffers( width, height, plan );
	else pAOVBuffers->Reset( width, height, plan );
}

unsigned int PixelBasedRasterizerHelper::GetProgressiveTotalSPP() const
{
	return pSampling ? pSampling->GetNumSamples() : 0;
}

#ifdef RISE_ENABLE_OIDN
double PixelBasedRasterizerHelper::EstimateDenoiseWorkPerMegapixel() const
{
	const unsigned int configured = pSampling ? pSampling->GetNumSamples() : 1;
	const unsigned int spp = r_max( configured, GetAdaptiveTargetSamples() );
	return r_max(spp, 1u) * DenoiseWorkPerMegaSample();
}

bool PixelBasedRasterizerHelper::ShouldDenoise() const
{
	// Cancellation state is intentionally NOT consulted here — see the
	// header doc for the rationale (cancelled renders still get
	// denoised, producing a "useful partial" rather than the raw
	// noisy partial).  The only base-class gate is the user's
	// `oidn_denoise` toggle.
	return bDenoisingEnabled;
}

unsigned int PixelBasedRasterizerHelper::GetDenoiseAOVSamplesPerPixel() const
{
	return 4;
}
#endif

bool PixelBasedRasterizerHelper::UseFilteredFilm() const
{
	if( !pPixelFilter ) return false;
	Scalar hw, hh;
	pPixelFilter->GetFilterSupport( hw, hh );
	return hw > 0.501 || hh > 0.501;
}

bool PixelBasedRasterizerHelper::ClampRegionToImage( const Rect* region, unsigned int w, unsigned int h, Rect& out )
{
	if( w == 0 || h == 0 ) return false;
	if( !region ) {
		out = Rect( 0, 0, h - 1, w - 1 );
		return true;
	}
	if( region->left > region->right || region->top > region->bottom ||
		region->left >= w || region->top >= h ) return false;
	out = Rect( region->top, region->left, r_min( region->bottom, h - 1 ), r_min( region->right, w - 1 ) );
	return true;
}

bool PixelBasedRasterizerHelper::IntersectRegion( const Rect& a, const Rect* b, Rect& out )
{
	if( !b ) {
		out = a;
		return a.left <= a.right && a.top <= a.bottom;
	}
	const unsigned int top = r_max( a.top, b->top );
	const unsigned int left = r_max( a.left, b->left );
	const unsigned int bottom = r_min( a.bottom, b->bottom );
	const unsigned int right = r_min( a.right, b->right );
	if( left > right || top > bottom ) return false;
	out = Rect( top, left, bottom, right );
	return true;
}

void PixelBasedRasterizerHelper::CopyRegion( const IRasterImage& src, IRasterImage& dst, const Rect& r )
{
	for( unsigned int y=r.top; y<=r.bottom; y++ ) {
		for( unsigned int x=r.left; x<=r.right; x++ ) {
			dst.SetPEL( x, y, src.GetPEL( x, y ) );
		}
	}
}

namespace
{
	void WarnScratchMismatchOnce( const char* who )
	{
		static std::atomic<bool> warned{ false };
		bool expected = false;
		if( warned.compare_exchange_strong( expected, true ) ) {
			GlobalLog()->PrintEx( eLog_Warning,
				"%s:: intermediate composition scratch is missing or does not match the image; "
				"returning the uncomposited image (scratch must be prepared before the pass)", who );
		}
	}
}

IRasterImage& PixelBasedRasterizerHelper::GetIntermediateOutputImage( IRasterImage& primary, const Rect* region ) const
{
	if( !pFilteredFilm || !pFilteredScratch ) {
		return primary;
	}

	const unsigned int w = primary.GetWidth();
	const unsigned int h = primary.GetHeight();
	if( pFilteredScratch->GetWidth() != w || pFilteredScratch->GetHeight() != h ) {
		WarnScratchMismatchOnce( "PixelBasedRasterizerHelper::GetIntermediateOutputImage" );
		return primary;
	}

	// Compose only the delivered region: copy the primary there, then
	// resolve the film over its intersection with the active output region.
	Rect composed( 0, 0, 0, 0 );
	if( !ClampRegionToImage( region, w, h, composed ) ) {
		return primary;
	}
	CopyRegion( primary, *pFilteredScratch, composed );

	Rect filmRegion( 0, 0, 0, 0 );
	if( IntersectRegion( composed, mHasActiveOutputRegion ? &mActiveOutputRegion : 0, filmRegion ) ) {
		pFilteredFilm->Resolve( *pFilteredScratch, &filmRegion );
	}

	return *pFilteredScratch;
}

void PixelBasedRasterizerHelper::ReleaseRenderScopedPreviewResources() const
{
	safe_release( pFilteredFilm );
	safe_release( pFilteredScratch );
}

void PixelBasedRasterizerHelper::ConfigureOutputRegion(
	const Rect* region,
	unsigned int width,
	unsigned int height
	) const
{
	mHasActiveOutputRegion = false;
	if( !region || width == 0 || height == 0 ||
		region->left > region->right || region->top > region->bottom ||
		region->left >= width || region->top >= height ) return;
	mActiveOutputRegion = Rect(
		region->top,
		region->left,
		r_min( region->bottom, height - 1 ),
		r_min( region->right, width - 1 ) );
	mHasActiveOutputRegion = true;
}

unsigned int PixelBasedRasterizerHelper::PredictTimeToRasterizeScene( const IScene& pScene, const ISampling2D& pSampling, unsigned int* pActualTime ) const
{
	if( pScene.HasTimeVaryingMedia() && gPreparedRenderDepth == 0u ) {
		GlobalLog()->PrintEasyError("time_varying_media_requires_prepared_prediction");
		return 0xFFFFFFFFu;
	}
	RequireFireRenderPreflight(
		pScene,FireRenderPreflightAuthorization::Prediction);
	// Snapshot the active camera once at function entry — keeps
	// all inner uses consistent and matches the per-pass contract
	// (structural camera changes must serialize against rendering;
	// see IScenePriv.h).
	const ICamera* pCam = pScene.GetCamera();
	if( !pCam ) {
		GlobalLog()->PrintSourceError( "PixelBasedRasterizerHelper::PredictTimeToRasterizeScene:: Scene contains no camera!", __FILE__, __LINE__ );
		return 0xFFFFFFFF;
	}

	if( pScene.GetIrradianceCache() ) {
		GlobalLog()->PrintEasyError( "PixelBasedRasterizerHelper::PredictTimeToRasterizeScene:: Irradiance caching is turned on, I can't accurate predict rendering time for this scene." );
		return 0xFFFFFFFF;
	}

	// The prediction is based on how long it takes to rasterize the set of random
	// rays given by the sampling kernel pSampling
	std::chrono::steady_clock::time_point tStart;

	// Create a runtime context
	RuntimeContext rc( GlobalRNG(), RuntimeContext::PASS_IRRADIANCE_CACHE, false );

	// Acquire scene dimensions from the active Film.
	const IFilm* pFilm = pScene.GetFilm();
	const unsigned int width = pFilm->GetWidth();
	const unsigned int height = pFilm->GetHeight();

	pCaster->AttachScene( &pScene );
	pScene.GetObjects()->PrepareForRendering();

	ISampling2D::SamplesList2D samples;
	pSampling.GenerateSamplePoints(rc.random, samples);
	if( samples.empty() ) {
		GlobalLog()->PrintEasyError( "Render time prediction needs at least one sample" );
		return std::numeric_limits<unsigned int>::max();
	}

	ISampling2D::SamplesList2D::const_iterator		m, n;

	tStart = std::chrono::steady_clock::now();

	for( m=samples.begin(), n=samples.end(); m!=n; m++ ) {
		RISEPel			c;
		Point2			ptOnScreen( width*(*m).x, height*(*m).y );

		Ray ray;
		if( pCam->GenerateRay( rc, ray, ptOnScreen ) ) {
			RasterizerState rast;
			rast.x = (unsigned int)ptOnScreen.x;
			rast.y = (unsigned int)ptOnScreen.y;
			TakeSingleSample( rc, rast, ray, c );
		}
	}

	const auto tEnd = std::chrono::steady_clock::now();

	Scalar		num_subsamples = 1;

	if( this->pSampling ) {
		num_subsamples = Scalar(this->pSampling->GetNumSamples());
	}

	const auto elapsed = ElapsedMilliseconds( tStart, tEnd );
	if( pActualTime ) *pActualTime = elapsed;
	const auto threads = std::max( 1, HowManyThreadsToSpawn() );
	const auto estimate = (Scalar(elapsed) / Scalar(samples.size())) * width * height * num_subsamples / threads;
	// Reserve UINT_MAX for prediction failure.
	constexpr auto largestEstimate = std::numeric_limits<unsigned int>::max() - 1;
	return static_cast<unsigned int>(std::min( estimate, Scalar(largestEstimate) ));
}

unsigned int PixelBasedRasterizerHelper::PredictTimeToRasterizeScenePrepared(
	const IScene& scene, const ISampling2D& sampling, unsigned int* actual,
	const Scalar nominal, IRenderPreparationController& controller ) const
{
	mLastRenderCompleted.store(false,std::memory_order_release);
	if( !PrepareAndFreeze(scene,*pCaster,nominal,nullptr,FIELD_BOTH,controller) )
		return 0xFFFFFFFFu;
	PreparedInvocationScope prepared;
	unsigned int result = 0xFFFFFFFFu;
	try { result = PredictTimeToRasterizeScene(scene,sampling,actual); }
	catch( ... ) { ReleasePreparedFreeze(controller); throw; }
	if( !ReleasePreparedFreeze(controller) ) return 0xFFFFFFFFu;
	return result;
}

void PixelBasedRasterizerHelper::DrawToggles( IRasterImage& image, const Rect& rc_region, const RISEColor& toggle_color, const double toggle_size ) const
{
	// The toggle size is in % of overall width/height
	const unsigned int toggle_width = static_cast<unsigned int>(double(rc_region.right-rc_region.left)*toggle_size);
	const unsigned int toggle_height = static_cast<unsigned int>(double(rc_region.bottom-rc_region.top)*toggle_size);

	// Do 8 clear ops to draw the toggle

	// Top Left
	Rect rcCurrentToggle(rc_region.top, rc_region.left, rc_region.top+toggle_height/4, rc_region.left+toggle_width);

	image.Clear( toggle_color, &rcCurrentToggle );

	rcCurrentToggle.right = rcCurrentToggle.left+toggle_width/4;
	rcCurrentToggle.bottom = rc_region.top+toggle_height;

	image.Clear( toggle_color, &rcCurrentToggle );

	// Top right
	rcCurrentToggle.left = rc_region.right-toggle_width;
	rcCurrentToggle.right = rc_region.right;
	rcCurrentToggle.top = rc_region.top;
	rcCurrentToggle.bottom = rc_region.top+toggle_height/4;

	image.Clear( toggle_color, &rcCurrentToggle );

	rcCurrentToggle.left = rc_region.right-toggle_width/4;
	rcCurrentToggle.bottom = rc_region.top+toggle_height;

	image.Clear( toggle_color, &rcCurrentToggle );

	// Bottom left
	rcCurrentToggle.left = rc_region.left;
	rcCurrentToggle.right = rcCurrentToggle.left+toggle_width/4;
	rcCurrentToggle.top = rc_region.bottom - toggle_height;
	rcCurrentToggle.bottom = rc_region.bottom;

	image.Clear( toggle_color, &rcCurrentToggle );

	rcCurrentToggle.top = rc_region.bottom - toggle_height/4;
	rcCurrentToggle.right = rcCurrentToggle.left+toggle_width;

	image.Clear( toggle_color, &rcCurrentToggle );

	// Bottom right
	rcCurrentToggle.left = rc_region.right-toggle_width;
	rcCurrentToggle.right = rc_region.right;
	rcCurrentToggle.top = rc_region.bottom-toggle_height/4;
	rcCurrentToggle.bottom = rc_region.bottom;

	image.Clear( toggle_color, &rcCurrentToggle );

	rcCurrentToggle.left = rc_region.right-toggle_width/4;
	rcCurrentToggle.top = rc_region.bottom-toggle_height;

	image.Clear( toggle_color, &rcCurrentToggle );
}

// L8 round 19 — tile-border dim.  See header doc for the design
// rationale.  Replaces `DrawToggles` at both call sites in
// `SPRasterizeSingleBlock` / `SPRasterizeSingleBlockOfAnimation`.
//
// Implementation: four non-overlapping rectangular strips covering
// the border ring (top, bottom, left, right — left/right exclude
// the corners which the top/bottom strips already covered).
// Inside each strip we read the pixel, multiply RGB by dim_factor,
// write it back.  Alpha is preserved.
//
// Hot-path note: we use `IRasterImage::GetPEL` / `SetPEL` rather
// than a contiguous-buffer memcpy because the underlying pixel
// storage differs across rasterizer implementations (RGB beauty,
// spectral wavelength bins, FilteredFilm, FrameStore view).  The
// per-pixel virtual dispatch is irrelevant on this code path —
// total work is ~1000 ops/block per render, which is well below
// noise even for a multi-thousand-block render.
void PixelBasedRasterizerHelper::DimTileBorder(
	IRasterImage& image,
	const Rect& rc_region,
	unsigned int border_w,
	double dim_factor ) const
{
	const unsigned int t = rc_region.top;
	const unsigned int b = rc_region.bottom;
	const unsigned int l = rc_region.left;
	const unsigned int r = rc_region.right;
	if( b <= t || r <= l ) return;

	const unsigned int H = b - t;
	const unsigned int W = r - l;

	// Per-pixel dim helper — captures `image` + `dim_factor` and
	// applies the multiply.  Tight inner loop; compiler will inline.
	auto dim_one = [&]( unsigned int x, unsigned int y ) {
		RISEColor c = image.GetPEL( x, y );
		c.base.r *= dim_factor;
		c.base.g *= dim_factor;
		c.base.b *= dim_factor;
		image.SetPEL( x, y, c );
	};

	// Edge case: block too small for two non-overlapping border
	// strips.  Happens at image edges where a block is clipped.
	// Dim the whole clipped region — no risk of double-dimming
	// from overlapping strips.
	if( H <= 2 * border_w || W <= 2 * border_w ) {
		for( unsigned int y = t; y < b; ++y ) {
			for( unsigned int x = l; x < r; ++x ) {
				dim_one( x, y );
			}
		}
		return;
	}

	// Top strip: full width, top `border_w` rows.
	for( unsigned int y = t; y < t + border_w; ++y ) {
		for( unsigned int x = l; x < r; ++x ) {
			dim_one( x, y );
		}
	}
	// Bottom strip: full width, bottom `border_w` rows.
	for( unsigned int y = b - border_w; y < b; ++y ) {
		for( unsigned int x = l; x < r; ++x ) {
			dim_one( x, y );
		}
	}
	// Left strip: excluding top/bottom strips already done.
	for( unsigned int y = t + border_w; y < b - border_w; ++y ) {
		for( unsigned int x = l; x < l + border_w; ++x ) {
			dim_one( x, y );
		}
	}
	// Right strip: excluding top/bottom strips already done.
	for( unsigned int y = t + border_w; y < b - border_w; ++y ) {
		for( unsigned int x = r - border_w; x < r; ++x ) {
			dim_one( x, y );
		}
	}
}

void* RasterizeBlock_ThreadProc( void* ptr )
{
	RasterizeBlockDispatcher* pDispatcher = (RasterizeBlockDispatcher*)ptr;
	pDispatcher->DoWork();

	return 0;
}

void* RasterizeBlockAnimation_ThreadProc( void* ptr )
{
	RasterizeBlockAnimationDispatcher* pDispatcher = (RasterizeBlockAnimationDispatcher*)ptr;
	pDispatcher->DoAnimWork();

	return 0;
}

void PixelBasedRasterizerHelper::SPRasterizeSingleBlock( const RuntimeContext& rc, IRasterImage& image, const IScene& scene, const Rect& rect, const unsigned int height ) const
{
	// Progressive tile-level early-out: skip if no pixel in the tile needs more samples.
	if( rc.pProgressiveFilm && rc.pProgressiveFilm->IsTileDone( rect, rc.totalProgressiveSPP ) ) {
		return;
	}

	const bool skipBlockOutput =
		mSuppressIntermediateOutput || SkipPerBlockIntermediateOutput();

	// L6e-1.1 — DrawToggles + the pre-block OutputIntermediateImage
	// dispatch BOTH moved inside the fsBracket window (below).  Why:
	//   * DrawToggles writes pixels into `image`; if `image` is the
	//     FrameStore beauty view, those writes need per-tile lock
	//     protection so concurrent direct-FrameStore readers don't
	//     observe a torn toggle-decoration mid-flight.
	//   * The OutputIntermediateImage call follows DrawToggles in
	//     the original code so that legacy IRasterizerOutput
	//     consumers see `image` WITH the toggle decoration drawn —
	//     this is the in-progress visual feedback.  Splitting the
	//     two would silently regress that visualisation (observers
	//     would see image without toggles).
	// Both happen inside the bracket below.

	// L6e-1 — When the rasterizer's per-pixel writes target the
	// canonical FrameStore (image IS mFrameStore->AsBeautyRasterImage()
	// per L6c-1's AcquireRenderImage), bracket the writes with
	// BeginTile / EndTile so concurrent readers (UI viewports,
	// encoders mid-render) see post-bracket state instead of torn
	// per-pixel writes.  The bracketing also bumps each tile's
	// generation counter and fires the FrameStore's observer chain
	// — which L6e-2 will use to drive direct-from-rasterizer-FrameStore
	// repaints (replacing the bridge VFS-internal FrameStore + the
	// FrameSink cross-store copy).
	//
	// Multi-tile coverage: the rasterizer's adaptive block size (8..64,
	// see AdaptiveTileSizer.cpp) may differ from the FrameStore's
	// fixed 32-pixel tile edge.  Cases:
	//   * block ≥ 32: one block covers 1 or more FrameStore tiles.
	//     We BeginTile / EndTile each tile that overlaps the block's
	//     pixel range.
	//   * block < 32: multiple blocks share a FrameStore tile; the
	//     per-tile exclusive lock serializes them.  Acceptable
	//     correctness + light perf cost for small dispatch sizes.
	//
	// The pixel-write loop below is intentionally unchanged.  Reordering
	// it (e.g. iterate tile-by-tile within the block) would change the
	// per-pixel RNG sample stream → byte-identity break against the
	// legacy `RISERasterImage` path.  Holding all overlapping tile
	// locks across the original row-major loop preserves the order.
	// L6e-1.1 — identity gate (was dim-only).  A private buffer
	// (e.g. BDPT path-guiding training image) sized at camera dims
	// would otherwise spuriously fire BeginTile/EndTile on every
	// FrameStore tile during the training pass, bumping generation
	// counters and firing OnTileComplete observers for tiles that
	// were never actually modified in `mFrameStore`.
	const bool fsBracket =
		( mFrameStore &&
		  &image == &mFrameStore->AsBeautyRasterImage() );
	size_t fsTx0 = 0, fsTy0 = 0, fsTx1 = 0, fsTy1 = 0;
	if( fsBracket ) {
		const size_t te = mFrameStore->TileEdge();
		fsTx0 = static_cast<size_t>( rect.left )   / te;
		fsTy0 = static_cast<size_t>( rect.top )    / te;
		fsTx1 = std::min( mFrameStore->TileCountX(),
		                  ( static_cast<size_t>( rect.right )  / te ) + 1 );
		fsTy1 = std::min( mFrameStore->TileCountY(),
		                  ( static_cast<size_t>( rect.bottom ) / te ) + 1 );
	}

	FrameStoreTileBracket tileBracket( fsBracket ? mFrameStore : nullptr,
		fsTx0, fsTy0, fsTx1, fsTy1 );

	// L6e-1.1 — Draw toggles + dispatch in-progress observer fire
	// INSIDE the bracket so toggle writes are lock-protected, and
	// observers still see the same toggle-decorated image they did
	// pre-fix.  Legacy IRasterizerOutput consumers run synchronously
	// on this thread; they don't recurse back into the FrameStore
	// for THIS rasterizer's mFrameStore, so holding all overlapping
	// tile locks across this dispatch is safe.
	//
	// CONTRACT (load-bearing for L6e-2 onwards): IRasterizerOutput
	// implementations MUST NOT call back into `mFrameStore`
	// (BeginTile/EndTile, Render, AsBeautyRasterImage()->GetPEL
	// without external sync) from inside `OutputIntermediateImage`.
	// We currently hold an exclusive lock on every overlapping tile;
	// re-entry would self-deadlock on the non-recursive
	// std::shared_mutex.  Audit of in-tree IRasterizerOutput impls
	// (FrameSink, FileRasterizerOutput, Win32WindowRasterizerOutput,
	// CallbackRasterizerOutputDispatch, ViewportFrameStore) confirms
	// none re-enter `mFrameStore` today.  L6e-2 direct-FrameStore
	// observers will use the IRenderObserver chain, NOT
	// IRasterizerOutput, and are a different code path.
	if( !skipBlockOutput ) {
		// L8 round 19 — dim a 5-pixel border around the block at
		// 40% brightness to signal "this block is being rendered".
		// Replaces the previous red corner-markers (`DrawToggles`):
		//   * Border dim preserves the BLOCK INTERIOR so the user
		//     can see previous-frame content fade away as variance
		//     reduces across progressive passes.
		//   * The 5-pixel ring is wide enough to be visible at
		//     typical viewport zoom levels without occluding much
		//     of the interior; the 0.4 dim factor gives strong
		//     visual contrast against full-brightness rendered
		//     pixels without crushing the previous-frame content
		//     to black.
		//   * Per-block cost: O(border_w × perimeter) ≈ ~1000
		//     pixel ops on a 64x64 block, well below noise on a
		//     multi-second render.
		DimTileBorder( image, rect, 5, 0.4 );

		ForEachRasterizerOutput([&]( IRasterizerOutput* output ) {
			output->OutputIntermediateImage( image, &rect );
		});
	}

	// L6e-3 follow-up — toggle visibility restoration.  Pre-L6e-2
	// the bridge received per-block intermediate updates via
	// `VFS::OutputIntermediateImage` (legacy IRasterizerOutput
	// chain) which copied the toggle-marked image to its internal
	// FrameStore + fired `OnTileComplete` on observers.  Bound-mode
	// VFS short-circuits OutputIntermediateImage entirely — the
	// only `OnTileComplete` events come from `BeginTile/EndTile` on
	// the canonical store, and the single `EndTile` at the end of
	// this block fires AFTER the per-pixel loop has overwritten
	// the toggles, so the user never sees them.
	//
	// Restoration: split the bracket.  Fire an EndTile pass here
	// (toggle-marked content visible to direct-FrameStore readers
	// like the bound VFS), then re-acquire the locks before the
	// per-pixel loop.  Net: 2 OnTileComplete events per block per
	// tile (was 1 post-L6e-1.1, was 2 pre-L6e-2 via the legacy
	// path — back to parity).  Bridges' tile-complete callbacks
	// see toggles briefly between events, then the final pixel
	// content.
	//
	// `skipBlockOutput`-true case (VCM): no toggles drawn → no
	// in-progress event needed → keep the single EndTile at the
	// end of the block.
	//
	// L8 round 6 — gated on `ShouldFireToggleObserverEvents()` so
	// `InteractivePelRasterizer` (~30Hz preview) can opt out: the
	// extra OnTileComplete fires drove a measurable per-frame
	// perf cost during fast manipulation (each fire goes through
	// the bridge's bufferMutex → vfs->RenderToBuffer → block
	// dispatch).  Interactive renders refresh the whole frame at
	// frame-complete cadence; per-tile toggles are noise rather
	// than useful progress.
	if( fsBracket && !skipBlockOutput && ShouldFireToggleObserverEvents() ) {
		tileBracket.Release();
		tileBracket.Acquire();
	}

	// L8 round 11 — time-based intra-block tile-bracket flush.
	//
	// Without this, a single rasterizer block on a heavy scene (deep
	// PT, complex BSDFs) can take many seconds.  During that time
	// the worker holds exclusive locks on all the block's FrameStore
	// tiles + the per-pixel loop never bumps `globalGeneration_`.
	// The platform bridge's 30 Hz polling timer (round 9) sees no
	// generation change and emits nothing — net visible effect: the
	// app looks hung between the start and end of a block, even
	// though workers are making real progress.
	//
	// Fix: every `kFlushInterval` of wall-clock time spent in the
	// per-pixel loop, EndTile + BeginTile every tile in the worker's
	// block.  EndTile releases the per-tile mutex, bumps the global
	// generation, fires observers (no-op for bound-mode VFS post
	// round-9), and BeginTile re-acquires the mutex.  The poll now
	// catches the generation advance and emits a partial-block
	// snapshot of the FrameStore.  100 ms gives ~10 visible updates
	// per second on heavy scenes; on fast scenes (block < 100 ms)
	// the flush is skipped and overhead is exactly zero.
	//
	// Order: each flush walks the same (tx, ty) order as the end-of-
	// block EndTile loop below, so per-tile observer fires are
	// consistent in cadence.  Total observer fires per block =
	// (1 + ceil(blockTime / kFlushInterval)) × tilesInBlock, vs the
	// previous 1 × tilesInBlock — for fast blocks this is one fire
	// per tile (unchanged); for slow blocks it grows linearly with
	// block time.
	//
	// Why not row-based: a row-based flush (e.g., every 8 rows) at
	// 8 µs/pixel = 2 ms / row gives a 16 ms flush cadence — too
	// frequent for fast scenes, and the per-flush mutex overhead
	// would dominate.  Time-based scales naturally with scene cost.
	using FlushClock = std::chrono::steady_clock;
	const auto kFlushInterval = std::chrono::milliseconds( 100 );
	auto lastFlush = FlushClock::now();
	bool earlyAbort = false;

	for( unsigned int y=rect.top; y<=rect.bottom; y++ )
	{
		for( unsigned int x=rect.left; x<=rect.right; x++ )
		{
			RISEColor	c;
			IntegratePixel( rc, x, y, height, scene, c );
			ColorMath::EnsurePositve(c.base);
			if( c.a < 0.0 ) c.a = 0.0;
			if( c.a > 1.0 ) c.a = 1.0;
			image.SetPEL( x, y, c );
		}

		// Outer-loop time check so the cost is one steady_clock::now()
		// per row, not per pixel.  Skip on the final row — the
		// end-of-block EndTile loop runs immediately after.
		if( fsBracket && !skipBlockOutput && y < rect.bottom ) {
			const auto now = FlushClock::now();
			if( now - lastFlush >= kFlushInterval ) {
				tileBracket.Release();
				tileBracket.Acquire();
				lastFlush = now;

				// L8 round 12+15 — intra-block cancellation check.
				// Heavy scenes with multi-second per-pixel blocks
				// otherwise can't see a pointer-move cancellation
				// until the dispatcher's per-block Progress check
				// fires at end-of-block — way too late for an
				// interactive UX (the preview-scale ramp can't react,
				// so it never bumps the scale up to "drop down to
				// lower resolution").
				//
				// Round 15 — query `IsCancelled()` directly instead
				// of calling `Progress(prog, tot)`.  The latter
				// doubles as a progress publisher; passing
				// `mProgressBase` (the dispatcher's per-pass starting
				// value) re-reports a STALE reading that is LOWER
				// than the dispatcher's most recent
				// `Progress(mProgressBase + idx*weight, ...)` per-block
				// publish.  The Swift / Qt / Kotlin progress-bar
				// observer just sees raw `progress/total`, so the bar
				// visibly bounced backward every 100 ms of block work
				// — user-reported.  `IsCancelled()` is a pure query
				// with no publish side effect.
				if( pProgressFunc && pProgressFunc->IsCancelled() ) {
					earlyAbort = true;
					break;
				}
			}
		}
	}

	(void)earlyAbort;  // The end-of-block EndTile loop below still runs
	                   // regardless — releases the tile mutexes that
	                   // were re-acquired by the last flush's BeginTile
	                   // loop.  The outer `RasterizeBlockDispatcher`
	                   // sees the cancellation through its own
	                   // per-block Progress check on the next
	                   // GetNextBlock call.

	if( fsBracket ) {
		// EndTile fires per-tile observers (OnTileComplete) and bumps
		// the global generation.  Order doesn't matter — each tile's
		// observer fire is independent.
		tileBracket.Release();
	}

	if( !skipBlockOutput ) {
		// Get the image for intermediate output.  With an active film the
		// result is a shared scratch composed ONLY over this block's rect
		// (other workers compose their own disjoint blocks concurrently),
		// so consumers must read inside `rect` only; otherwise the primary.
		IRasterImage& outputImage = GetIntermediateOutputImage( image, &rect );

		// Also iterate through outputs and get them to intermediate rasterize
		ForEachRasterizerOutput([&]( IRasterizerOutput* output ) {
			output->OutputIntermediateImage( outputImage, &rect );
		});
	}
}

void PixelBasedRasterizerHelper::SPRasterizeSingleBlockOfAnimation(
	const RuntimeContext& rc,
	IRasterImage& image,
	const IScene& scene,
	const Rect& rect,
	const unsigned int height,
	const AnimFrameData& framedata
	) const
{
	// Progressive tile-level early-out: skip if no pixel in the tile
	// needs more samples.  Mirrors SPRasterizeSingleBlock so VCM's
	// per-iteration progressive film properly short-circuits converged
	// tiles during animation.
	if( rc.pProgressiveFilm && rc.pProgressiveFilm->IsTileDone( rect, rc.totalProgressiveSPP ) ) {
		return;
	}

	// Mirror SPRasterizeSingleBlock: when the rasterizer opts out of
	// per-block intermediate output (VCM does, because each pass is 1
	// SPP and flushing after every 32×32 block both wastes I/O and
	// paints visible "rasterizer blocks" over the whole-image preview
	// that the per-pass Resolve writes).
	const bool skipBlockOutput =
		mSuppressIntermediateOutput || SkipPerBlockIntermediateOutput();

	// L6e-1.1 — DrawToggles + the in-progress observer dispatch
	// moved INSIDE the fsBracket window (below); see comment in
	// SPRasterizeSingleBlock for rationale.

	// L6e-1 — same FrameStore tile bracketing as SPRasterizeSingleBlock
	// (see comment block in that method).  Iteration order preserved.
	// L6e-1.1 — identity gate (was dim-only); see comment in
	// SPRasterizeSingleBlock.
	const bool fsBracket =
		( mFrameStore &&
		  &image == &mFrameStore->AsBeautyRasterImage() );
	size_t fsTx0 = 0, fsTy0 = 0, fsTx1 = 0, fsTy1 = 0;
	if( fsBracket ) {
		const size_t te = mFrameStore->TileEdge();
		fsTx0 = static_cast<size_t>( rect.left )   / te;
		fsTy0 = static_cast<size_t>( rect.top )    / te;
		fsTx1 = std::min( mFrameStore->TileCountX(),
		                  ( static_cast<size_t>( rect.right )  / te ) + 1 );
		fsTy1 = std::min( mFrameStore->TileCountY(),
		                  ( static_cast<size_t>( rect.bottom ) / te ) + 1 );
	}

	FrameStoreTileBracket tileBracket( fsBracket ? mFrameStore : nullptr,
		fsTx0, fsTy0, fsTx1, fsTy1 );

	// L6e-1.1 — block-border dim + in-progress observer dispatch
	// inside the bracket; see SPRasterizeSingleBlock for rationale.
	// L8 round 19 — `DrawToggles` replaced with `DimTileBorder`;
	// preserves the variable name `drewToggles` for downstream gate
	// reuse but the actual visual is now a 5-pixel border dim.
	const bool drewToggles =
		( !skipBlockOutput && framedata.field == FIELD_BOTH );
	if( drewToggles ) {
		DimTileBorder( image, rect, 5, 0.4 );

		ForEachRasterizerOutput([&]( IRasterizerOutput* output ) {
			output->OutputIntermediateImage( image, &rect );
		});
	}

	// L6e-3 follow-up — split bracket so direct-FrameStore observers
	// (post-L6e-2 bound VFS) see the border-dimmed content briefly
	// before per-pixel writes overwrite it.  See SPRasterizeSingleBlock
	// for the rationale; this is the animation-path twin.
	// L8 round 6 — same per-rasterizer gate as the static path.
	if( fsBracket && drewToggles && ShouldFireToggleObserverEvents() ) {
		tileBracket.Release();
		tileBracket.Acquire();
	}

	// L8 round 11 — time-based intra-block flush; see
	// SPRasterizeSingleBlock for the rationale.  Same shape for the
	// animation path so heavy animated scenes get the same partial-
	// block visibility.
	using FlushClockAnim = std::chrono::steady_clock;
	const auto kFlushIntervalAnim = std::chrono::milliseconds( 100 );
	auto lastFlushAnim = FlushClockAnim::now();
	bool earlyAbortAnim = false;

	for( unsigned int y=rect.top; y<=rect.bottom; y++ ) {
		if( framedata.field == FIELD_BOTH || y%2 == (unsigned int)framedata.field ) {
			const Scalar base_scanline_time = framedata.base_cur_time + framedata.scanningRate*y;

			for( unsigned int x=rect.left; x<=rect.right; x++ ) {
				const Scalar base_pixel_time = base_scanline_time + framedata.pixelRate*x;

				Scalar start = 0;
				if( framedata.exposure > 0 ) {
					if( framedata.pixelRate ) {
						start = base_pixel_time;
					} else if( framedata.scanningRate ) {
						start = base_scanline_time;
					} else {
						start = framedata.base_cur_time;
					}
				}

				RISEColor	c;
				IntegratePixel( rc, x, y, height, scene, c, framedata.exposure>0, start, framedata.exposure );
				ColorMath::EnsurePositve(c.base);
				if( c.a < 0.0 ) c.a = 0.0;
				if( c.a > 1.0 ) c.a = 1.0;
				image.SetPEL( x, y, c );
			}
		}

		if( fsBracket && !skipBlockOutput && y < rect.bottom ) {
			const auto now = FlushClockAnim::now();
			if( now - lastFlushAnim >= kFlushIntervalAnim ) {
				tileBracket.Release();
				tileBracket.Acquire();
				lastFlushAnim = now;

				// L8 round 12+15 — intra-block cancellation check
				// (anim path twin of the static path's check).  See
				// SPRasterizeSingleBlock comment for rationale.
				if( pProgressFunc && pProgressFunc->IsCancelled() ) {
					earlyAbortAnim = true;
					break;
				}
			}
		}
	}
	(void)earlyAbortAnim;

	if( fsBracket ) {
		tileBracket.Release();
	}

	if( !skipBlockOutput ) {
		// After every sequence block, iterate through outputs and get
		// them to intermediate-rasterize.  Skipped for VCM etc.
		ForEachRasterizerOutput([&]( IRasterizerOutput* output ) {
			output->OutputIntermediateImage( image, &rect );
		});
	}
}

bool PixelBasedRasterizerHelper::RasterizeScenePass(
	const RuntimeContext::PASS pass,
	const IScene& scene,
	IRasterImage& image,
	const Rect* pRect,
	IRasterizeSequence& seq
	) const
{
	unsigned int startx, starty, endx, endy;
	unsigned int width = image.GetWidth();
	unsigned int height = image.GetHeight();
	BoundsFromRect( startx, starty, endx, endy, pRect, width, height );

	int threads = HowManyThreadsToSpawn();

	static const int MAX_THREADS = 10000;

	if( threads > MAX_THREADS ) {
		threads = MAX_THREADS;
	}

	if( threads > 1 ) {

		// Start the raster sequence
		seq.Begin( startx, endx, starty, endy );

		// Reuse the global thread pool instead of spawning fresh
		// pthreads per pass.  The dispatcher's atomic tile counter
		// does the work distribution; the pool just provides the
		// persistent workers.

		RasterizeBlockDispatcher dispatcher(
			pass, image, scene, seq, *this, pProgressFunc,
			mProgressBase, mProgressWeight, mProgressTotal );

		ThreadPool& pool = GlobalThreadPool();
		const unsigned int numWorkers = static_cast<unsigned int>( threads );

		// FREEZE GUARD (deferred realization): bracket the parallel pixel
		// loop so DisplacedGeometry::Realize() asserts (DEBUG) if any thread
		// tries to realize scene build-work mid-render.  The scene is
		// immutable here; all geometry must have been Realize()d already in
		// RayCaster::AttachScene.  RAII so the gauge is released even if a
		// worker throws.
		RenderParallelScope renderParallelScope;
		pool.ParallelFor( numWorkers, [&dispatcher]( unsigned int /*workerIdx*/ ) {
			dispatcher.DoWork();
		} );

		return !dispatcher.WasCancelled() &&
			!( pProgressFunc && pProgressFunc->IsCancelled() );
	} else {
		ThreadLocalSplatBufferTaskScope splatTask;

		// Legacy "render in the background" mode: the SP branch runs
		// the entire render on THIS thread (typically the CLI main
		// thread), bypassing the pool whose workers are already at
		// reduced priority.  Lower this thread too so the "every
		// render participant at reduced priority" contract holds.
		// QoS on macOS can only be lowered, not raised — that's fine
		// because legacy mode is explicit opt-in for the whole render
		// lifetime; we don't restore.
		if( GlobalOptions().ReadBool( "force_all_threads_low_priority", false ) ) {
			Threading::riseSetThreadLowPriority( 0 );
		}

		// Otherwise call the SP code
		// Create a runtime context
		RuntimeContext rc( GlobalRNG(), pass, false );
		PrepareRuntimeContext( rc );

		// Get all the parts of the scene we have to render in the order we have to
		// render them
		seq.Begin( startx, endx, starty, endy );

		const unsigned int numseq = seq.NumRegions();
		const bool hasMedium = SceneHasParticipatingMedium( scene );
		unsigned long long progressBits = 0;
		std::memcpy( &progressBits, &mProgressBase, sizeof( progressBits ) );
		const unsigned int baseMediumSeed = hasMedium ? DeriveSeed(
			LockedLibcRand(),
			progressBits ^ ( static_cast<unsigned long long>( pass ) * 0x9E3779B97F4A7C15ULL ) ) : 0u;
		bool completed = true;

		for( unsigned int i=0; i<numseq; i++ ) {
			const Rect rect = seq.GetNextRegion();

			if( pProgressFunc && ( i > 0 || ( mProgressTotal > 0 && mProgressBase > 0 ) ) )	{
				double num, denom;
				if( mProgressTotal > 0 ) {
					num   = mProgressBase + static_cast<double>(i) * mProgressWeight;
					denom = mProgressTotal;
				} else {
					num   = static_cast<double>(i);
					denom = static_cast<double>(numseq-1);
				}
				if( !pProgressFunc->Progress( num, denom ) ) {
					completed = false;
					break;		// abort the render
				}
			}

			const unsigned long long tileKey =
				( static_cast<unsigned long long>( rect.top ) << 32 ) |
				static_cast<unsigned long long>( rect.left );
			ScopedMediumTileSeed mediumSeed( hasMedium ? DeriveSeed( baseMediumSeed, tileKey ) : 0u, hasMedium );
			SPRasterizeSingleBlock( rc, image, scene, rect, height );
			if( pProgressFunc && pProgressFunc->IsCancelled() ) {
				completed = false;
				break;
			}
		}

		// MP-path dispatcher workers flush via DoWork's exit hook.
		// The SP path has no such hook — flush explicitly so any t=1
		// splats this thread collected reach the SplatFilm before
		// the caller (BDPT/VCM/MLT) resolves it.  Also unbinds the
		// TLS buffer so a later render's new SplatFilm can't trip
		// over a dangling pointer.
		FlushCallingThreadSplatBuffer();

		return completed;
	}
}

void PixelBasedRasterizerHelper::RasterizeScene(
	const IScene& pScene,
	const Rect* pRect,
	IRasterizeSequence* pRasterSequence
	) const
{
	mLastRenderCompleted.store(false,std::memory_order_release);
	if( pScene.HasTimeVaryingMedia() && gPreparedRenderDepth == 0u ) {
		GlobalLog()->PrintEasyError("time_varying_media_requires_prepared_render");
		return;
	}
	FireOutputTopologyLease fireOutputTopologyLease(
		*this,pScene,FireRenderPreflightAuthorization::Render);
	// Snapshot once at entry — see PredictTimeToRasterizeScene.  Tier 2 §5.5:
	// a free-fly ViewportPose supplies a viewport-private override camera the
	// interactive still-frame renders THROUGH; the real scene still flows to the
	// caster (so IScenePriv/Scene downcasts — photon build, light-sampler regen —
	// keep working).  nullptr = render through the scene camera (the default and
	// the only path production / animation ever take).
	// EXPRESSION MEMO (Utilities/ExpressionMemo.h).  THE BELT-AND-BRACES
	// BUMP: a render pass is starting, so whatever moved since the last
	// one -- an editor edit, an agent tool call, a geometry swap -- is
	// covered here even if it travelled through a seam the enumerated
	// mutation sites do not name.  Within the pass the scene is
	// immutable (docs/ARCHITECTURE.md), so nothing bumps again and the
	// tables stay warm for the whole frame.
	ExpressionMemo::Invalidate();

	const ICamera* pCam = m_pViewportCameraOverride ? m_pViewportCameraOverride : pScene.GetCamera();
	if( !pCam ) {
		GlobalLog()->PrintSourceError( "PixelBasedRasterizerHelper::RasterizeScene:: Scene contains no camera!", __FILE__, __LINE__ );
		return;
	}
	AOVBufferUnwindGuard aovUnwindGuard( pAOVBuffers );
	RasterizerScopeExit renderScratch( [this]() {
		ReleaseRenderScopedPreviewResources();
	} );
	RasterizerScopeExit renderProgress( [this, base=mProgressBase, weight=mProgressWeight, total=mProgressTotal]() {
		mProgressBase = base;
		mProgressWeight = weight;
		mProgressTotal = total;
	} );

	// Landing 5: propagate the camera's photographic exposure
	// compensation to every output once at render entry.  Default
	// 0 (= no compensation) preserves pre-L5 behaviour for all
	// non-physical cameras.  Both the still-render path
	// (RasterizeScene) and the animation path (RenderFrameOfAnimation)
	// must run this — pixelpel_rasterizer for a still goes through
	// RasterizeScene, so the animation-path-only propagation we
	// originally wired was a missed call site.
	{
		const Scalar camEV = pCam->GetExposureCompensationEV();
		ForEachRasterizerOutput([&]( IRasterizerOutput* output ) {
			output->SetCameraExposureCompensationEV( camEV );
		});
	}

	// Profiling: reset all counters/phases at render entry so successive
	// renders within one CLI session don't accumulate.  Manual start/end
	// for the Render phase (rather than RAII) so we can call
	// PrintProfilingReport() while the Render bucket is already populated.
	RISE_PROFILE_RESET();
#ifdef RISE_ENABLE_PROFILING
	const auto renderProfilingStart = std::chrono::steady_clock::now();
#endif

#ifdef RISE_ENABLE_OIDN
	// Stamp render-start wall clock for duration telemetry.
	// Auto quality uses configured work (DL-360), never this timer.
	BeginRenderTimer();
#endif

	// Acquire scene dimensions from the active Film.
	const IFilm* pFilm = pScene.GetFilm();
	const unsigned int width = pFilm->GetWidth();
	const unsigned int height = pFilm->GetHeight();
	ConfigureOutputRegion( pRect, width, height );

	IRasterImage* pImage = AcquireRenderImage( width, height );
	RasterizerScopeExit imageOwner( [&]() {
		if( pImage ) {
			ReleaseRenderImage( std::exchange(pImage,nullptr) );
		}
	} );

	// Allocate film buffer for wide-support pixel filter reconstruction
	safe_release( pFilteredFilm );
	safe_release( pFilteredScratch );
	if( UseFilteredFilm() ) {
		pFilteredFilm = new FilteredFilm( width, height );
		if( UsesFilteredPreviewScratch() ) {
			pFilteredScratch = new RISERasterImage( width, height, RISEColor( 0, 0, 0, 0 ) );
		}
	}

	PrepareImageForNewRender( *pImage, pRect );

	// GetIntermediateOutputImage composes only the delivered region into the
	// scratch, so seed the rest from the prepared image: outside a regional
	// crop a preview must show the preserved film, not the scratch's
	// transparent black.  Single-threaded here, before any worker starts.
	if( pFilteredScratch ) {
		Rect wholeImage( 0, 0, 0, 0 );
		if( ClampRegionToImage( 0, width, height, wholeImage ) ) {
			CopyRegion( *pImage, *pFilteredScratch, wholeImage );
		}
	}

	pCaster->AttachScene( &pScene );

	// Eagerly build spatial acceleration structures (BSP/octree) from current
	// world-space bounding boxes before any multi-threaded rendering begins.
	pScene.GetObjects()->PrepareForRendering();

	if( !ValidateSceneForRasterizer( pScene ) ) {
		return;
	}

	// Build any pending photon maps (deferred from scene parse).  Safe window:
	// after PrepareForRendering but before any worker thread spawns — matches
	// the irradiance-cache pre-pass precedent below.  Idempotent: consumed
	// requests leave pending=false so repeated RasterizeScene calls are no-ops.
	// Gate the deferred shoot on the active rasterizer actually consuming photon
	// maps; PT/BDPT/VCM/MLT (own transport) leave the shoots pending (see header).
	if( ConsumesScenePhotonMaps() ) {
		if( IScenePriv* pScenePriv = dynamic_cast<IScenePriv*>( &const_cast<IScene&>( pScene ) ) ) {
			pScenePriv->BuildPendingPhotonMaps( pProgressFunc );
		}
	}

	// Pre-render hook (e.g. path guiding training)
	PreRenderSetup( pScene, pRect );

	// Compute tile size once — keeps tilesPerThread ≥ 8 across all
	// image dimensions and thread counts.
	unsigned int tileEdge = ComputeTileSize(
		width, height,
		static_cast<unsigned int>( HowManyThreadsToSpawn() ),
		8, 8, 64 );

	// L8 round 8 — align to the FrameStore's tile grid when the
	// rasterizer is writing through `mFrameStore->AsBeautyRasterImage()`
	// (the typical L6c+ path).  Without alignment, adaptive tile sizes
	// smaller than `mFrameStore->TileEdge()` cause multiple worker
	// blocks to compete for the same FrameStore tile's exclusive
	// lock, producing a `bufferMutex_ ↔ tile` lock inversion with the
	// synchronous `OnTileComplete` observer dispatch.  See
	// `AlignTileSizeToFrameStore` doc for the full root cause.
	if( mFrameStore ) {
		tileEdge = AlignTileSizeToFrameStore(
			tileEdge, static_cast<unsigned int>( mFrameStore->TileEdge() ) );
	}

	// If there is no raster sequence, create a default one
	IRasterizeSequence* blocks = 0;
	RasterizerScopeExit blocksOwner( [&]() {
		safe_release( blocks );
	} );
	if( !pRasterSequence ) {
		blocks = CreateDefaultRasterSequence( tileEdge );
		pRasterSequence = blocks;
	}
	bool mainPassCompleted = true;

	// We should do the irradiance pass to populate the cache
	const IIrradianceCache* pIrradianceCache = pScene.GetIrradianceCache();
	if( pIrradianceCache && !pIrradianceCache->Precomputed() ) {
		MortonRasterizeSequence* irrad_seq = new MortonRasterizeSequence( tileEdge );
		RasterizerScopeExit irrad_seqOwner( [&]() {
			safe_release( irrad_seq );
		} );
		RISERasterImage* pIrradScratch = pRect ?
			new RISERasterImage( width, height, RISEColor( 0, 0, 0, 0 ) ) : 0;
		RasterizerScopeExit pIrradScratchOwner( [&]() {
			safe_release( pIrradScratch );
		} );
		IRasterImage& irradImage = pIrradScratch ?
			static_cast<IRasterImage&>( *pIrradScratch ) : *pImage;
		if( pProgressFunc ) {
			pProgressFunc->SetTitle( "Irradiance Pass: " );
		}
		const bool savedSuppress = mSuppressIntermediateOutput;
		FilteredFilm* const pSavedFilteredFilm = pFilteredFilm;
		IRasterImage* const pSavedFilteredScratch = pFilteredScratch;
		mSuppressIntermediateOutput = pIrradScratch != 0;
		if( pIrradScratch ) {
			// Filtering state belongs to the requested beauty pass. Letting the
			// hidden full-film cache pass accumulate into it would make those
			// outside samples reappear in regional previews and the final resolve.
			pFilteredFilm = 0;
			pFilteredScratch = 0;
		}
		bool cacheCompleted = false;
		try {
			// The irradiance cache is scene-wide: even a regional beauty render
			// must populate it over the full film before declaring it complete.
			cacheCompleted = RasterizeScenePass(
				RuntimeContext::PASS_IRRADIANCE_CACHE,
				pScene, irradImage, 0, *irrad_seq );
		} catch( ... ) {
			mSuppressIntermediateOutput = savedSuppress;
			pFilteredFilm = pSavedFilteredFilm;
			pFilteredScratch = pSavedFilteredScratch;
			safe_release( pIrradScratch );
			safe_release( irrad_seq );
			throw;
		}
		mSuppressIntermediateOutput = savedSuppress;
		pFilteredFilm = pSavedFilteredFilm;
		pFilteredScratch = pSavedFilteredScratch;
		if( cacheCompleted ) {
			pIrradianceCache->FinishedPrecomputation();
		} else {
			mainPassCompleted = false;
		}
		safe_release( pIrradScratch );
		safe_release( irrad_seq );

		// The full-frame path retains its historical irradiance preview.
		// The regional path used a scratch image and intentionally publishes
		// nothing until its requested beauty pixels have been rendered.
		if( !pRect ) {
			IRasterImage& outputImage = GetIntermediateOutputImage( *pImage, 0 );
			ForEachRasterizerOutput([&]( IRasterizerOutput* output ) {
				output->OutputIntermediateImage( outputImage, 0 );
			});
		}

		if( pProgressFunc ) {
			pProgressFunc->SetTitle( "Rasterizing Scene: " );
		}
	}

	if( mainPassCompleted ) {
		PrepareAOVBuffers_( width, height );

	if( progressiveConfig.enabled && pSampling )
	{
		// Progressive multi-pass rendering: split the total SPP budget
		// into passes of samplesPerPass each.  Between passes, flush
		// intermediate images to output callbacks for live preview.
		// Converged pixels (via Welford variance) are skipped in later
		// passes; when all pixels converge, break early.

		const unsigned int totalSPP = GetProgressiveTotalSPP();
		const unsigned int spp = progressiveConfig.samplesPerPass > 0 ? progressiveConfig.samplesPerPass : 1;
		const unsigned int numPasses = (totalSPP + spp - 1) / spp;

		ProgressiveFilm progFilm( width, height );
		RasterizerScopeExit progressiveState( [this, previous=mProgressiveFilm, total=mTotalProgressiveSPP]() {
			mProgressiveFilm = previous;
			mTotalProgressiveSPP = total;
		} );
		mProgressiveFilm = &progFilm;
		mTotalProgressiveSPP = totalSPP;

		ISampling2D* pSavedSampling = pSampling;

		// Compute total work units across all passes: tiles × totalSPP.
		// Used by the block dispatcher to report a single 0..1 progress
		// bar across the entire render instead of resetting each pass.
		// Tile divisor MUST match the adaptive `tileEdge` used below,
		// otherwise the dispatcher's actual numTiles and our computed
		// numTilesPerPass diverge and the progress bar overshoots /
		// undershoots 100 %.
		unsigned int renderStartX, renderStartY, renderEndX, renderEndY;
		BoundsFromRect( renderStartX, renderStartY, renderEndX, renderEndY, pRect, width, height );
		const unsigned int renderPixelsX = renderEndX - renderStartX + 1;
		const unsigned int renderPixelsY = renderEndY - renderStartY + 1;
		const unsigned int tilesX = ( renderPixelsX + tileEdge - 1 ) / tileEdge;
		const unsigned int tilesY = ( renderPixelsY + tileEdge - 1 ) / tileEdge;
		const unsigned int numTilesPerPass = tilesX * tilesY;
		const double totalProgressUnits =
			static_cast<double>( numTilesPerPass ) *
			static_cast<double>( totalSPP );

		double accumulatedProgress = 0;

		// Preview cadence — decouple from iteration cadence so we
		// don't resolve + write a PNG every pass on small-scene VCM
		// (where iterations can fire 25×/sec).  Target 7.5 s by
		// default; user can override via scene option in future.
		PreviewScheduler previewScheduler( 7.5 );

		for( unsigned int passIdx = 0; passIdx < numPasses; passIdx++ )
		{
			const unsigned int passSPP = r_min( spp, totalSPP - passIdx * spp );

			ISampling2D* pPassSampling = pSavedSampling->Clone();
			RasterizerScopeExit samplingOwner( [&]() {
				safe_release( pPassSampling );
			} );
			pPassSampling->SetNumSamples( passSPP );
			ScopedActiveSampling samplingOverride( *this, pPassSampling );

			OnProgressivePassBegin( pScene, passIdx );

			if( pProgressFunc ) {
				pProgressFunc->SetTitle( "Rasterizing Scene: " );
			}

			// Thread the weighted progress params through to the
			// block dispatcher.  Each tile in this pass contributes
			// passSPP work units; we start at accumulatedProgress.
			mProgressBase   = accumulatedProgress;
			mProgressWeight = static_cast<double>( passSPP );
			mProgressTotal  = totalProgressUnits;

			MortonRasterizeSequence* pPassSeq = new MortonRasterizeSequence( tileEdge );
			RasterizerScopeExit pPassSeqOwner( [&]() {
				safe_release( pPassSeq );
			} );
			const bool passCompleted = RasterizeScenePass( RuntimeContext::PASS_NORMAL, pScene, *pImage, pRect, *pPassSeq );
			safe_release( pPassSeq );

			accumulatedProgress += static_cast<double>( numTilesPerPass ) *
			                       static_cast<double>( passSPP );

			samplingOverride.Restore();
			safe_release( pPassSampling );

			if( !passCompleted ) {
				GlobalLog()->PrintEx( eLog_Event,
					"Progressive:: Cancelled after pass %u/%u",
					passIdx+1, numPasses );
				if( progFilm.CountDone( 1, pRect ) > 0 ) {
					FrameStoreBulkBracket bracket( mFrameStore, *pImage );
					progFilm.Resolve( *pImage, GetAdaptiveShowMap(), GetAdaptiveTargetSamples(), pRect );
				}
				mainPassCompleted = false;
				break;
			}

			const bool isFinalPass = ( passIdx == numPasses - 1 );
			const bool runPreview  = isFinalPass || previewScheduler.ShouldRunPreview();

			if( runPreview ) {
				// Intermediate preview: rebuild the displayed image from the
				// accumulated progressive state so every update is cumulative.
				{
					// L6e-1.1 — bracket the full-image Resolve via
					// RAII so concurrent UI readers see the
					// post-Resolve image, never a torn half-resolved
					// state.  Exception-safe: if Resolve throws, the
					// destructor still releases every tile lock.
					FrameStoreBulkBracket bracket( mFrameStore, *pImage );
					progFilm.Resolve( *pImage, GetAdaptiveShowMap(), GetAdaptiveTargetSamples(), pRect );
				}

				IRasterImage& outputImage = GetIntermediateOutputImage( *pImage, PreviewCompositionRegion() );
				ForEachRasterizerOutput([&]( IRasterizerOutput* output ) {
					output->OutputIntermediateImage( outputImage, pRect );
				});
				previewScheduler.MarkPreviewRan();

				// Convergence check runs alongside preview — user gets
				// early exit no later than the next preview interval.
				const uint64_t doneCount = progFilm.CountDone( totalSPP, pRect );
				const uint64_t renderPixelCount =
					static_cast<uint64_t>( renderPixelsX ) * renderPixelsY;
				if( doneCount >= renderPixelCount ) {
					GlobalLog()->PrintEx( eLog_Event,
						"Progressive:: All pixels complete after pass %u/%u",
						passIdx+1, numPasses );
					break;
				}
			}
		}

		if( pAOVBuffers ) {
			for( unsigned int y=0; y<height; y++ ) {
				for( unsigned int x=0; x<width; x++ ) {
					const ProgressivePixel& px = progFilm.Get( x, y );
					if( px.alphaSum > 0 ) {
						pAOVBuffers->Normalize( x, y, 1.0 / px.alphaSum );
					}
				}
			}
		}

		mProgressiveFilm = 0;
		mTotalProgressiveSPP = 0;
		mProgressBase = mProgressWeight = mProgressTotal = 0;
	}
	else
	{
		if( pProgressFunc ) {
			pProgressFunc->SetTitle( "Rasterizing Scene: " );
		}
		mainPassCompleted = RasterizeScenePass( RuntimeContext::PASS_NORMAL, pScene, *pImage, pRect, *pRasterSequence );
	}
	}

	// Resolve filtered film: overwrites per-pixel inline estimates with
	// properly filter-reconstructed values.
	// When OIDN denoising is active, skip the film resolve: OIDN is
	// trained on raw MC noise and works poorly on filter-reconstructed
	// images (negative lobes / ringing confuse the denoiser).  The
	// inline box-filtered estimate provides the clean input OIDN needs.
	// When `GetAdaptiveShowMap()` is on, the progressive-resolve step
	// has already written the authoritative heatmap to *pImage;
	// FilteredFilm carries beauty XYZ which would overwrite the
	// heatmap.  Skip the resolve so the heatmap survives to the
	// outputs.  See PixelBasedRasterizerHelper.h GetAdaptiveShowMap
	// docs for the broader contract.
	if( pFilteredFilm && !GetAdaptiveShowMap() ) {
		// L6e-1.1 — bracket the full-image filter resolve via RAII.
		FrameStoreBulkBracket bracket( mFrameStore, *pImage );
#ifdef RISE_ENABLE_OIDN
		if( !bDenoisingEnabled ) {
			pFilteredFilm->Resolve( *pImage, pRect );
		}
#else
		pFilteredFilm->Resolve( *pImage, pRect );
#endif
	}

#ifdef RISE_ENABLE_PROFILING
	{
		const auto renderProfilingEnd = std::chrono::steady_clock::now();
		const auto ns = (unsigned long long)
			std::chrono::duration_cast<std::chrono::nanoseconds>(
				renderProfilingEnd - renderProfilingStart ).count();
		RISE::AddPhaseNanos( RISE::kPhase_Render, ns );
	}
#endif
	RISE_PROFILE_REPORT(GlobalLog());

	if( blocks ) {
		safe_release( blocks );
		blocks = 0;
	}

	const bool fireProvenanceActive = mFrameStore &&
		!mFrameStore->Meta().renderFidelityStatus.empty();
	if( !mainPassCompleted && fireProvenanceActive ) {
		IRasterImage& outputImage = GetIntermediateOutputImage( *pImage, PreviewCompositionRegion() );
		ForEachRasterizerOutput([&]( IRasterizerOutput* output ) {
			output->OutputIntermediateImage( outputImage, pRect );
		});
	} else {
#ifdef RISE_ENABLE_OIDN
	// Skip OIDN entirely when show_adaptive_map is on — the
	// authoritative output is the heatmap from the progressive
	// resolve, denoising it would mangle the grayscale ramp.
	const bool bWillDenoise = ( pAOVBuffers && ShouldDenoise() && !GetAdaptiveShowMap() );
#endif

	// Complete and publish requested AOVs independently of OIDN.  Pure
	// path-tracing families fill these inline during the beauty pass; a
	// legacy estimator with no PixelAOV hook pays one primary-ray fallback.
	if( pAOVBuffers ) {
#ifdef RISE_ENABLE_OIDN
		const unsigned int fallbackSPP = GetDenoiseAOVSamplesPerPixel();
#else
		const unsigned int fallbackSPP = 1;
#endif
		if( pAOVBuffers->NeedsFallback() ) {
			CollectFirstHitAOVs( pScene, *pCaster, *pAOVBuffers, fallbackSPP,
				mDenoisingPrefilter, pRect );
		}
		PropagateAOVsToFrameStore_( *pAOVBuffers, pRect );
		// FrameStore now owns the copied depth plane. Drop the float scratch
		// before denoising/output (both can throw) and before the observer
		// compacts its 7-B/pixel sidecar. OIDN needs only albedo+normal.
		pAOVBuffers->ReleaseDepthStorage();
	}

#ifdef RISE_ENABLE_OIDN
	bool appliedDenoise = false;
	if( bWillDenoise && ShouldDenoise() ) {
		// Write the pre-denoised (but fully splatted) image to file-based
		// outputs under the normal filename.  Non-file outputs no-op and
		// wait for the denoised final via FlushDenoisedToOutputs.
		FlushPreDenoisedToOutputs( *pImage, pRect, 0 );
		if( pProgressFunc ) {
			pProgressFunc->SetTitle( "Denoising: " );
		}
		{
			// L6e-1.1 — bracket the full-image OIDN denoise via RAII.
			// ApplyDenoise reads `*pImage` row-by-row and overwrites
			// every pixel with the denoised output; a concurrent
			// reader would otherwise observe a torn read/write
			// mid-frame.  Critically, OIDN is one of the few
			// bracketed sites that REALISTICALLY can throw (CUDA /
			// Metal device errors, OOM in scratch buffers); the
			// RAII guard's destructor unwinds correctly in that case
			// where the previous Begin/End-pair pattern would have
			// leaked all tile locks → process-wide deadlock.
			FrameStoreBulkBracket bracket( mFrameStore, *pImage );
			// A new interactive gesture may have superseded this release
			// quantum while the bulk bracket waited for a reader.
			if( ShouldDenoise() ) {
				const double renderElapsedSeconds = GetRenderElapsedSeconds();
				OnBeforeDenoise( renderElapsedSeconds );
				if( pRect ) {
					mDenoiser->ApplyDenoiseRegion( *pImage, *pAOVBuffers, width, height,
						pRect->left, pRect->top, pRect->right, pRect->bottom,
						mDenoisingQuality, mDenoisingDevice, mDenoisingPrefilter,
						EstimateDenoiseWorkPerMegapixel() );
				} else {
					mDenoiser->ApplyDenoise( *pImage, *pAOVBuffers, width, height,
						mDenoisingQuality, mDenoisingDevice, mDenoisingPrefilter,
						EstimateDenoiseWorkPerMegapixel() );
				}
				appliedDenoise = true;
			}
		}

		// File outputs write the denoised image with a "_denoised" suffix;
		// non-file outputs forward to OutputImage so they still see the
		// denoised final (matching pre-change behavior).
		if( appliedDenoise ) {
			FlushDenoisedToOutputs( *pImage, pRect, 0 );
		} else {
			FlushToOutputs( *pImage, pRect, 0 );
		}
	} else {
		FlushToOutputs( *pImage, pRect, 0 );
	}
#else
	FlushToOutputs( *pImage, pRect, 0 );
#endif
	}

	// Post-render hook (e.g. path guiding cleanup)
	PostRenderCleanup();

	safe_release( pFilteredFilm );
	pFilteredFilm = 0;
	safe_release( pFilteredScratch );
	pFilteredScratch = 0;
	imageOwner.Run();
	// Defensive no-op on the normal path (depth was released immediately
	// after propagation); still protects early-return configurations.
	if( pAOVBuffers ) pAOVBuffers->ReleaseDepthStorage();
#ifdef RISE_ENABLE_OIDN
	if( !bDenoisingEnabled ) {
#endif
		delete pAOVBuffers;
		pAOVBuffers = 0;
#ifdef RISE_ENABLE_OIDN
	}
#endif
	mLastRenderCompleted.store(mainPassCompleted,std::memory_order_release);
	aovUnwindGuard.Dismiss();
}

void PixelBasedRasterizerHelper::RasterizeScenePrepared(
	const IScene& scene, const Scalar nominal,
	IRenderPreparationController& controller, const Rect* rect,
	IRasterizeSequence* sequence ) const
{
	mLastRenderCompleted.store(false,std::memory_order_release);
	if( !PrepareAndFreeze(scene,*pCaster,nominal,rect,FIELD_BOTH,controller) ) return;
	PreparedInvocationScope prepared;
	try { RasterizeScene(scene,rect,sequence); }
	catch( ... ) { ReleasePreparedFreeze(controller); throw; }
	if( !ReleasePreparedFreeze(controller) )
		mLastRenderCompleted.store(false,std::memory_order_release);
}

bool PixelBasedRasterizerHelper::RenderFrameOfAnimationPass(
	const RuntimeContext::PASS pass,
	const IScene& pScene,
	const Rect* pRect,
	const FIELD field,
	IRasterImage& image,
	const Scalar time,
	IRasterizeSequence& seq,
	const AnimFrameData& framedata
	) const
{
	// Compute the bounds of the region we are going to render
	unsigned int startx, starty, endx, endy;
	unsigned int width = image.GetWidth();
	unsigned int height = image.GetHeight();
	BoundsFromRect( startx, starty, endx, endy, pRect, width, height );

	int threads = HowManyThreadsToSpawn();

	// A motion-blurred frame (exposure > 0) gives every pixel sample its
	// own scene time.  DL-465: when every animated element of the frame is
	// time-indexable and the rasterizer supports it, each render thread
	// poses its OWN clones of the moving elements at its samples' times
	// (TimeIndexedMotionBlur.h), so the frame renders multi-threaded with
	// exactly the per-sample look.  Otherwise the per-sample path moves the
	// shared scene and must render on this one thread.
	TimeIndexedFrame* pTimeFrame = 0;
	if( framedata.exposure > 0 && pass == RuntimeContext::PASS_NORMAL &&
		SupportsTimeIndexedMotionBlur() &&
		GlobalOptions().ReadBool( "time_indexed_motion_blur", true ) )
	{
		std::string reason;
		pTimeFrame = TimeIndexedFrame::TryCreate( pScene, reason );
		if( !pTimeFrame && !mTimeIndexedFallbackLogged ) {
			mTimeIndexedFallbackLogged = true;
			GlobalLog()->PrintEx( eLog_Warning, "RenderFrameOfAnimationPass:: motion-blurred frame renders single-threaded "
				"(per-sample scene time): %s cannot be time-indexed (DL-465)", reason.c_str() );
		}
	}
	struct TimeFrameGuard {
		TimeIndexedFrame*& f;
		explicit TimeFrameGuard( TimeIndexedFrame*& frame ) : f( frame ) {}
		~TimeFrameGuard() {
			if( f ) {
				GlobalLog()->PrintDelete( f, __FILE__, __LINE__ );
				delete f;
				f = 0;
			}
		}
	} timeFrameGuard( pTimeFrame );

	if( threads>1 && ( framedata.exposure==0 || pTimeFrame ) ) {

		// Start the raster sequence
		seq.Begin( startx, endx, starty, endy );

		// Reuse the global thread pool (see RasterizeScenePass above).

		RasterizeBlockAnimationDispatcher dispatcher(
			pass, image, pScene, seq, *this, pProgressFunc, framedata,
			mProgressBase, mProgressWeight, mProgressTotal, pTimeFrame );

		ThreadPool& pool = GlobalThreadPool();
		const unsigned int numWorkers = static_cast<unsigned int>( threads );
		// Freeze guard (RenderParallelScope.h): all geometry is realized single-threaded in
		// RayCaster::AttachScene; assert (DEBUG) if a worker realizes mid-render.
		RenderParallelScope renderParallelScope;
		pool.ParallelFor( numWorkers, [&dispatcher]( unsigned int /*workerIdx*/ ) {
			dispatcher.DoAnimWork();
		} );
		return !dispatcher.WasCancelled() &&
			!( pProgressFunc && pProgressFunc->IsCancelled() );

	} else {
		ThreadLocalSplatBufferTaskScope splatTask;

		// Legacy low-priority: lower this caller thread too so it
		// joins the rest of the render at reduced priority.  See
		// RasterizeScenePass for the full rationale.
		if( GlobalOptions().ReadBool( "force_all_threads_low_priority", false ) ) {
			Threading::riseSetThreadLowPriority( 0 );
		}

		// Call the SP code

		// Create a runtime context
		RuntimeContext rc( GlobalRNG(), pass, false );
		PrepareRuntimeContext( rc );

		// DL-465: a single thread still poses its own clones when the frame
		// is time-indexable (one thread available) -- same samples, same
		// times, same random draws as moving the shared scene.
		TimeIndexedThread timeView( pTimeFrame );

		seq.Begin( startx, endx, starty, endy );
		const unsigned int numseq = seq.NumRegions();
		const bool hasMedium = SceneHasParticipatingMedium( pScene );
		unsigned long long animProgressBits = 0;
		std::memcpy( &animProgressBits, &mProgressBase, sizeof( animProgressBits ) );
		const unsigned int baseAnimMediumSeed = hasMedium ? DeriveSeed(
			LockedLibcRand(),
			animProgressBits ^ ( static_cast<unsigned long long>( pass ) * 0x9E3779B97F4A7C15ULL ) ^ 0x517CC1B727220A95ULL ) : 0u;
		bool completed = true;

		for( unsigned int i=0; i<numseq; i++ ) {
			const Rect rect = seq.GetNextRegion();

			if( pProgressFunc && ( i > 0 || ( mProgressTotal > 0 && mProgressBase > 0 ) ) )	{
				// Match the multithreaded dispatcher: in weighted mode
				// (mProgressTotal>0, set by the animation driver) report a
				// single movie-wide fraction so single-threaded / exposure
				// (motion-blur) animation frames advance the bar across the
				// whole animation instead of resetting 0..1 every frame.
				// Legacy per-pass 0..1 when mProgressTotal==0.
				double num, denom;
				if( mProgressTotal > 0 ) {
					num   = mProgressBase + static_cast<double>(i) * mProgressWeight;
					denom = mProgressTotal;
				} else {
					num   = static_cast<double>(i);
					denom = static_cast<double>(numseq-1);
				}
				if( !pProgressFunc->Progress( num, denom ) ) {
					completed = false;
					break;		// abort the render
				}
			}

			const unsigned long long tileKey =
				( static_cast<unsigned long long>( rect.top ) << 32 ) |
				static_cast<unsigned long long>( rect.left );
			ScopedMediumTileSeed mediumSeed( hasMedium ? DeriveSeed( baseAnimMediumSeed, tileKey ) : 0u, hasMedium );
			SPRasterizeSingleBlockOfAnimation( rc, image, pScene, rect, height, framedata );
			if( pProgressFunc && pProgressFunc->IsCancelled() ) {
				completed = false;
				break;
			}
		}

		// Mirrors the non-animation SP path: explicitly flush the
		// TLS splat buffer now that the workers won't do it for us.
		FlushCallingThreadSplatBuffer();
		return completed;
	}
}

bool PixelBasedRasterizerHelper::FrameShutterInterval(
	const ICamera& cam,
	const Scalar time,
	const unsigned int width,
	const unsigned int height,
	Scalar& t0,
	Scalar& t1
	)
{
	const Scalar exposure = cam.GetExposureTime();
	if( !( exposure > 0 ) ) {
		return false;
	}
	const Scalar scanningRate = cam.GetScanningRate();
	const Scalar pixelRate = cam.GetPixelRate();

	// The same base time RenderFrameOfAnimation computes, and the same
	// per-pixel start SPRasterizeSingleBlockOfAnimation adds to it; each
	// sample then draws its time in [start, start + exposure].
	Scalar base = time - exposure*0.5;
	if( pixelRate ) {
		base = time - (height/2*scanningRate) - (width/2*pixelRate);
	} else if( scanningRate ) {
		base = time - (height/2*scanningRate);
	}
	const Scalar ySpan = ( pixelRate || scanningRate ) ? scanningRate*Scalar( height ? height-1 : 0 ) : 0;
	const Scalar xSpan = pixelRate ? pixelRate*Scalar( width ? width-1 : 0 ) : 0;
	t0 = base + r_min( Scalar( 0 ), ySpan ) + r_min( Scalar( 0 ), xSpan );
	t1 = base + r_max( Scalar( 0 ), ySpan ) + r_max( Scalar( 0 ), xSpan ) + exposure;
	return true;
}

void PixelBasedRasterizerHelper::PrepareSceneForFrame(
	const IScene& pScene,
	const Scalar time,
	const bool bHasKeyframedObjects,
	const unsigned int width,
	const unsigned int height,
	const bool bSweepShutter
	) const
{
	IAnimator* pAnimator = pScene.GetAnimator();
	const IObjectManager* pObjects = pScene.GetObjects();

	// Fire prepared renders freeze external transform mutation; the
	// frame-time evaluation and shutter sweep below are internal to the
	// render (same scope EvaluatePreparedAnimator uses).
	PreparedInternalTransformScope preparedTransformScope;
	pAnimator->EvaluateAtTime( time );
	pObjects->ClearMotionBounds();

	if( !bHasKeyframedObjects ) {
		// Nothing moves, so per-sample scene-graph re-composes are pointless.
		pObjects->BeginMotionSweep();
		pObjects->EndMotionSweep();
		pObjects->PrepareForRendering();
		// Geometry/grid preparation can advance the light generation even
		// without animator keys. Attach checks that generation and refreshes
		// stale proposal tables while leaving unchanged scenes on its fast path.
		if(pCaster)pCaster->AttachScene(&pScene);
		return;
	}

	// Rebuild spatial structure after transforms update but before
	// SetSceneTime, which regenerates photon maps via ray tracing.
	// (Invalidating also drops any swept boxes, so do it first.)
	pObjects->InvalidateSpatialStructure();

	// DL-457: under exposure every pixel sample (and every photon time
	// stratum) moves the scene to its own time, but the spatial structure
	// is built once, here.  Bound every object over the whole interval:
	// sample the animator uniformly across it AND at every keyframe time
	// inside it, and union each object's box.  Exact for motion linear
	// between those times; the object manager pads each box by half the
	// largest change between consecutive samples for motion that curves
	// between them (see IObjectManager.h's scope note).
	const ICamera* pCam = pScene.GetCamera();
	Scalar t0 = time, t1 = time;
	// A fire temporal hold keeps all animation at the nominal time (no
	// per-sample animator mutation), so there is no shutter to sweep.
	if( bSweepShutter && !pScene.FireTemporalHold() && pCam &&
		FrameShutterInterval( *pCam, time, width, height, t0, t1 ) ) {
		// The photon tracers sample [time - E/2, time + E/2] whatever the
		// scanning / pixel rate (PhotonTracer.h).
		const Scalar exposure = pCam->GetExposureTime();
		t0 = r_min( t0, time - exposure*0.5 );
		t1 = r_max( t1, time + exposure*0.5 );

		static const unsigned int kShutterSamples = 64;
		std::vector<Scalar> times;
		times.reserve( kShutterSamples + 1 );
		for( unsigned int k = 0; k <= kShutterSamples; k++ ) {
			times.push_back( t0 + ( t1 - t0 ) * Scalar( k ) / Scalar( kShutterSamples ) );
		}
		pAnimator->CollectKeyframeTimes( t0, t1, times );
		std::sort( times.begin(), times.end() );

		pObjects->BeginMotionSweep();
		for( std::size_t k = 0; k < times.size(); k++ ) {
			AnimateSceneToSampleTime( pScene, times[k] );
			pObjects->AccumulateMotionBounds();
			// DL-463 (b): the light tables too -- a light dark, turned away
			// or elsewhere at the frame time must stay selectable.
			if( pCaster ) {
				pCaster->AccumulateLightMotionSample();
			}
		}
		// Back to the nominal pose, hierarchy included, so the re-bake
		// inside PrepareForRendering sees nothing move (a move there
		// would invalidate, and with it drop the swept boxes).
		AnimateSceneToSampleTime( pScene, time );
		pObjects->EndMotionSweep();
	}
	pObjects->PrepareForRendering();

	// DL-463 (b): the RayCaster's light-selection tables (alias weights,
	// light BVH boxes / cones, the set of lights kept at all) were built
	// once, at attach; rebuild them for this frame -- from the swept
	// samples above under exposure -- so a moving, turning or dimming
	// light is not culled or dropped.  (Static scenes keep the attach-time
	// tables: nothing animates, so nothing could change.)
	if( pCaster ) {
		pCaster->RefreshLightSamplers();
	}
}

bool PixelBasedRasterizerHelper::RenderFrameOfAnimation(
	const IScene& pScene,
	const Rect* pRect,
	const FIELD field,
	IRasterImage& image,
	const Scalar time,
	IRasterizeSequence& seq,
	const bool resetAOVs
	) const
{
	// EXPRESSION MEMO (Utilities/ExpressionMemo.h).  THE BELT-AND-BRACES
	// BUMP: a render pass is starting, so whatever moved since the last
	// one -- an editor edit, an agent tool call, a geometry swap -- is
	// covered here even if it travelled through a seam the enumerated
	// mutation sites do not name.  Within the pass the scene is
	// immutable (docs/ARCHITECTURE.md), so nothing bumps again and the
	// tables stay warm for the whole frame.
	ExpressionMemo::Invalidate();

#ifdef RISE_ENABLE_OIDN
	// Reset per-frame wall-time telemetry instead of accumulating animation
	// time. Auto quality uses configured work (DL-360), never this timer.
	BeginRenderTimer();
#endif
	RasterizerScopeExit frameProgress( [this, base=mProgressBase, weight=mProgressWeight, total=mProgressTotal]() {
		mProgressBase = base;
		mProgressWeight = weight;
		mProgressTotal = total;
	} );
	// Each frame starts a fresh planned AOV accumulation, whether or not
	// OIDN is compiled/enabled. Interlaced animation renders the two fields
	// through separate calls into the same image/AOV set; only the first field
	// may reset, or the second would erase half of the auxiliary observation.
	if( resetAOVs ) {
		PrepareAOVBuffers_( image.GetWidth(), image.GetHeight() );
	}

	// Snapshot once at entry — see PredictTimeToRasterizeScene.
	const ICamera* pCam = pScene.GetCamera();
	if( !pCam ) {
		GlobalLog()->PrintSourceError( "PixelBasedRasterizerHelper::RenderFrameOfAnimation:: Scene contains no camera!", __FILE__, __LINE__ );
		return false;
	}

	// Exposure time can change from frame to frame
	const Scalar exposure = pCam->GetExposureTime();
	const Scalar scanningRate = pCam->GetScanningRate();
	const Scalar pixelRate = pCam->GetPixelRate();

	// Landing 5: propagate the camera's photographic exposure
	// compensation to every output once per frame.  ICamera default
	// is 0 (= no compensation), so cameras that don't opt in to
	// physical units leave the outputs unchanged and existing
	// scenes render bit-identically.
	{
		const Scalar camEV = pCam->GetExposureCompensationEV();
		ForEachRasterizerOutput([&]( IRasterizerOutput* output ) {
			output->SetCameraExposureCompensationEV( camEV );
		});
	}

	// NOTE: deliberately NO per-frame progress reset here.  The
	// animation driver (RasterizeSceneAnimation) reports a single
	// movie-wide 0..1 progress fraction across ALL frames via
	// mProgressBase/mProgressTotal.  The old DoAnimationFrameProgress(0,1)
	// reset progress to 0% at the start of every frame, which made the
	// GUI progress bar AND the ETA estimator restart each frame instead
	// of tracking the whole animation.

	Scalar base_cur_time = (time-(exposure*0.5));

	// When we have scanning rates or pixel rates, then 'exposure' takes a different meaning
	// 'exposure' normally means the amount of time the entire image is exposed to the scene
	// However if the scanningRate is non zero, then 'exposure' is the amount of time that
	// scanline is exposed to the scene.
	// If pixelRate is set, then 'exposure' is amount of time each pixel is exposed to the scene
	// This representation isn't necessarily physically-based, but if the user places their own
	// contraints on how they use this, it is possible to do the physically correct thing
	if( pixelRate ) {
		base_cur_time = time - (image.GetHeight()/2*scanningRate) - (image.GetWidth()/2*pixelRate);
	} else if( scanningRate ) {
		base_cur_time = time - (image.GetHeight()/2*scanningRate);
	}

	mTimeIndexedFallbackLogged = false;	// DL-465: one note per frame

	AnimFrameData framedata;
	framedata.base_cur_time = base_cur_time;
	framedata.exposure = exposure;
	framedata.field = field;
	framedata.pixelRate = pixelRate;
	framedata.scanningRate = scanningRate;

	// Pre-render hook: e.g. VCM traces light subpaths and populates its
	// light vertex store here.  RasterizeScene calls this before the
	// main render; the animation path historically skipped it, so the
	// eye pass queried an empty store and users saw the block
	// dispatcher paint tile-by-tile instead of VCM's normal whole-
	// image progressive preview.  PreRenderSetup is idempotent across
	// frames — VCM clears and rebuilds its store each call.  It may
	// also flip progressiveConfig.enabled / samplesPerPass on for VM;
	// the per-iteration loop below honors that just like RasterizeScene.
	// DL-462: the second field of an interlaced frame continues the
	// frame the first field started; tell the subclass hook so it keeps
	// the frame-wide splat film / adaptive counter instead of resetting
	// them (which dropped the first field's splats: ~half energy).
	{
		struct ContinuationFlag {
			bool& f;
			ContinuationFlag( bool& flag, bool v ) : f( flag ) { f = v; }
			~ContinuationFlag() { f = false; }
		} continuation( mContinuingInterlacedFrame, !resetAOVs );
		// DL-463: tell the hook a per-pass shutter time is possible for
		// this frame, so a store pass 0 would rebuild anyway is not traced
		// at the frame time first.
		// A fire temporal hold disables the per-pass shutter time (see the
		// progressive loop below), so the hook must build its frame-time state.
		ContinuationFlag perPassCandidate( mPerPassShutterTimeCandidate,
			framedata.exposure > 0 && framedata.pixelRate == 0 && framedata.scanningRate == 0 &&
			!pScene.FireTemporalHold() );
		if( !ValidateSceneForRasterizer( pScene ) ) {
			return false;
		}
		PreRenderSetup( pScene, pRect );
	}

	// Capture the progress base the animation caller set for this
	// frame — the per-pass loop below extends it; the caller advances
	// it once we return.
	const double frameStartBase = mProgressBase;

	const IIrradianceCache* pIrradianceCache = pScene.GetIrradianceCache();
	if( pIrradianceCache && !pIrradianceCache->Precomputed() ) {
		unsigned int tileEdgeAnim = ComputeTileSize(
			image.GetWidth(), image.GetHeight(),
			static_cast<unsigned int>( HowManyThreadsToSpawn() ),
			8, 8, 64 );
		// L8 round 8 — align to FrameStore tile grid.  See
		// `AlignTileSizeToFrameStore` doc.
		if( mFrameStore && &image == &mFrameStore->AsBeautyRasterImage() ) {
			tileEdgeAnim = AlignTileSizeToFrameStore(
				tileEdgeAnim, static_cast<unsigned int>( mFrameStore->TileEdge() ) );
		}
		MortonRasterizeSequence* irrad_seq = new MortonRasterizeSequence( tileEdgeAnim );
		RasterizerScopeExit irrad_seqOwner( [&]() {
			safe_release( irrad_seq );
		} );
		RISERasterImage* pIrradScratch = pRect ?
			new RISERasterImage( image.GetWidth(), image.GetHeight(), RISEColor( 0, 0, 0, 0 ) ) : 0;
		RasterizerScopeExit pIrradScratchOwner( [&]() {
			safe_release( pIrradScratch );
		} );
		IRasterImage& irradImage = pIrradScratch ?
			static_cast<IRasterImage&>( *pIrradScratch ) : image;
		// Null-guarded like the still-render twin above (RasterizeScene's irradiance block): a
		// null pProgressFunc is the DESIGNED state for a progress-less render now that the
		// Job::Rasterize family actively detaches the retained callback on a null progress slot.
		if( pProgressFunc ) {
			pProgressFunc->SetTitle( "Irradiance Pass: " );
		}
		// Use legacy per-pass progress for the irradiance pre-pass so
		// it doesn't pollute the movie-wide progress accounting.
		const double savedBase   = mProgressBase;
		const double savedWeight = mProgressWeight;
		const double savedTotal  = mProgressTotal;
		mProgressBase = mProgressWeight = mProgressTotal = 0;
		const bool savedSuppress = mSuppressIntermediateOutput;
		FilteredFilm* const pSavedFilteredFilm = pFilteredFilm;
		IRasterImage* const pSavedFilteredScratch = pFilteredScratch;
		mSuppressIntermediateOutput = pIrradScratch != 0;
		if( pIrradScratch ) {
			pFilteredFilm = 0;
			pFilteredScratch = 0;
		}
		bool cacheCompleted = false;
		try {
			cacheCompleted = RenderFrameOfAnimationPass(
				RuntimeContext::PASS_IRRADIANCE_CACHE, pScene, 0,
				field, irradImage, time, *irrad_seq, framedata );
		} catch( ... ) {
			mSuppressIntermediateOutput = savedSuppress;
			pFilteredFilm = pSavedFilteredFilm;
			pFilteredScratch = pSavedFilteredScratch;
			mProgressBase   = savedBase;
			mProgressWeight = savedWeight;
			mProgressTotal  = savedTotal;
			safe_release( pIrradScratch );
			safe_release( irrad_seq );
			throw;
		}
		mSuppressIntermediateOutput = savedSuppress;
		pFilteredFilm = pSavedFilteredFilm;
		pFilteredScratch = pSavedFilteredScratch;
		mProgressBase   = savedBase;
		mProgressWeight = savedWeight;
		mProgressTotal  = savedTotal;
		if( cacheCompleted ) {
			pIrradianceCache->FinishedPrecomputation();
		}
		safe_release( pIrradScratch );
		safe_release( irrad_seq );
		if( pProgressFunc ) {
			pProgressFunc->SetTitle( "Rasterizing Animation: " );
		}
		if( !cacheCompleted ) {
			PostRenderCleanup();
			if( pFilteredFilm ) pFilteredFilm->Clear();
			return false;
		}
	}
	bool frameCompleted = true;

	// Main render — progressive loop (VCM SPPM-style) or single pass.
	// Mirrors RasterizeScene's progressive path: split total SPP into
	// passes of samplesPerPass each, rebuild per-iteration state via
	// OnProgressivePassBegin, and resolve ProgressiveFilm into `image`
	// between passes so preview refreshes the whole frame rather than
	// appearing block-by-block.
	if( progressiveConfig.enabled && pSampling )
	{
		const unsigned int width = image.GetWidth();
		const unsigned int height = image.GetHeight();

		const unsigned int totalSPP = GetProgressiveTotalSPP();
		const unsigned int spp = progressiveConfig.samplesPerPass > 0 ? progressiveConfig.samplesPerPass : 1;
		const unsigned int numPasses = (totalSPP + spp - 1) / spp;

		ProgressiveFilm progFilm( width, height );
		RasterizerScopeExit progressiveState( [this, previous=mProgressiveFilm, total=mTotalProgressiveSPP]() {
			mProgressiveFilm = previous;
			mTotalProgressiveSPP = total;
		} );
		mProgressiveFilm = &progFilm;
		mTotalProgressiveSPP = totalSPP;

		ISampling2D* pSavedSampling = pSampling;

		unsigned int tileEdgeAnim = ComputeTileSize(
			width, height,
			static_cast<unsigned int>( HowManyThreadsToSpawn() ),
			8, 8, 64 );
		// L8 round 8 — align to FrameStore tile grid (animation
		// progressive path).  See `AlignTileSizeToFrameStore` doc.
		if( mFrameStore && &image == &mFrameStore->AsBeautyRasterImage() ) {
			tileEdgeAnim = AlignTileSizeToFrameStore(
				tileEdgeAnim, static_cast<unsigned int>( mFrameStore->TileEdge() ) );
		}

		// Number of tiles we'll dispatch per pass — matches what
		// MortonRasterizeSequence will produce below.  Used to extend
		// mProgressBase by (tiles × passSPP) per pass so the single
		// movie-wide progress bar advances smoothly across passes.
		unsigned int animStartX, animStartY, animEndX, animEndY;
		BoundsFromRect( animStartX, animStartY, animEndX, animEndY, pRect, width, height );
		const unsigned int animTilesX = ( ( animEndX - animStartX + 1 ) + tileEdgeAnim - 1 ) / tileEdgeAnim;
		const unsigned int animTilesY = ( ( animEndY - animStartY + 1 ) + tileEdgeAnim - 1 ) / tileEdgeAnim;
		const unsigned int animNumTiles = animTilesX * animTilesY;

		PreviewScheduler previewScheduler( 7.5 );

		// DL-463 (a): per-pass shutter time.  A rasterizer whose passes
		// share a light store across all eye samples (VCM with merging)
		// traces each pass -- store and eye samples alike -- at ONE time of
		// the shutter: pass k draws its time uniformly in stratum pi(k) of
		// numPasses equal strata, pi a random permutation drawn per frame,
		// so the pass average is an unbiased estimate of the shutter
		// average and merges never pair light and eye vertices from
		// different times.  The permutation is load-bearing: adaptive
		// sampling stops a converged pixel after a PREFIX of the passes
		// (and the merge radius shrinks with the pass index), and any
		// prefix of a random permutation is uniform over the shutter --
		// strata in order would give an early-converging pixel the
		// shutter's start only.  The scene is static within a
		// pass, so the pass renders with exposure 0 (multi-threaded, no
		// per-sample re-pose).  Per-pixel scanning / pixel rates give every
		// pixel its own shutter, which one scene time cannot serve: those
		// keep the per-sample path (DL-463 residual).
		// A fire temporal hold keeps every animated element at the nominal
		// time (no shared-animator mutation per sample or per pass), so the
		// per-pass shutter time is disabled under it.
		const bool fireTemporalHold = pScene.FireTemporalHold();
		const bool perPassTime = framedata.exposure > 0 &&
			framedata.pixelRate == 0 && framedata.scanningRate == 0 &&
			!fireTemporalHold && WantsPerPassShutterTime();
		if( framedata.exposure > 0 && !perPassTime && !fireTemporalHold && WantsPerPassShutterTime() ) {
			GlobalLog()->PrintEasyWarning( "RenderFrameOfAnimation:: motion blur with a scanning / pixel rate keeps "
				"per-sample times; the merging light store is traced at the frame time (DL-465)" );
		}
		AnimFrameData passFrameData = framedata;
		if( perPassTime ) {
			passFrameData.exposure = 0;
		}
		struct PerPassFlag {
			bool& f;
			PerPassFlag( bool& flag, bool v ) : f( flag ) { f = v; }
			~PerPassFlag() { f = false; }
		} perPassFlag( mPerPassShutterTime, perPassTime );
		std::vector<unsigned int> passStratum;
		if( perPassTime ) {
			passStratum.resize( numPasses );
			for( unsigned int k = 0; k < numPasses; k++ ) {
				passStratum[k] = k;
			}
			for( unsigned int k = numPasses; k > 1; k-- ) {
				const unsigned int j = r_min( k - 1, static_cast<unsigned int>( GlobalRNG().CanonicalRandom() * k ) );
				std::swap( passStratum[k - 1], passStratum[j] );
			}
		}

		double accumulatedFrameProgress = 0.0;

		for( unsigned int passIdx = 0; passIdx < numPasses; passIdx++ )
		{
			const unsigned int passSPP = r_min( spp, totalSPP - passIdx * spp );

			ISampling2D* pPassSampling = pSavedSampling->Clone();
			RasterizerScopeExit samplingOwner( [&]() {
				safe_release( pPassSampling );
			} );
			pPassSampling->SetNumSamples( passSPP );
			ScopedActiveSampling samplingOverride( *this, pPassSampling );

			if( perPassTime ) {
				const Scalar u = GlobalRNG().CanonicalRandom();
				AnimateSceneToSampleTime( pScene,
					framedata.base_cur_time + framedata.exposure * ( Scalar( passStratum[passIdx] ) + u ) / Scalar( numPasses ) );
			}

			OnProgressivePassBegin( pScene, passIdx );

			if( pProgressFunc ) {
				pProgressFunc->SetTitle( mProgressTotal > 0 ? "Rasterizing Animation: " : "Rasterizing Field/Frame: " );
			}

			// Extend mProgressBase by the cumulative tile-sample units
			// consumed by earlier passes in THIS frame (including uneven tail
			// passes when totalSPP is not a multiple of spp).
			mProgressBase   = frameStartBase + accumulatedFrameProgress;
			mProgressWeight = static_cast<double>( passSPP );

			MortonRasterizeSequence* pPassSeq = new MortonRasterizeSequence( tileEdgeAnim );
			RasterizerScopeExit pPassSeqOwner( [&]() {
				safe_release( pPassSeq );
			} );
			const int resolveFieldParity = ( field == FIELD_BOTH ) ? -1 : static_cast<int>( field );
			const bool passCompleted = RenderFrameOfAnimationPass( RuntimeContext::PASS_NORMAL, pScene, pRect, field, image, time, *pPassSeq, passFrameData );
			safe_release( pPassSeq );

			samplingOverride.Restore();
			safe_release( pPassSampling );

			if( !passCompleted ) {
				GlobalLog()->PrintEx( eLog_Event,
					"RenderFrameOfAnimation:: cancelled during pass %u/%u",
					passIdx+1, numPasses );
				frameCompleted = false;
				break;
			}

			accumulatedFrameProgress += static_cast<double>( animNumTiles ) * static_cast<double>( passSPP );

			// Cancellation between passes — break before the remaining
			// iterations so the outer animation loop can flush this
			// frame's partial image (or decide to skip it).  Use the
			// movie-wide progress fraction when in weighted mode so the
			// bar reports one continuous 0..1 across the whole render.
			if( pProgressFunc ) {
				double num, denom;
				if( mProgressTotal > 0 ) {
					num   = frameStartBase + accumulatedFrameProgress;
					denom = mProgressTotal;
				} else {
					num   = static_cast<double>(passIdx+1);
					denom = static_cast<double>(numPasses);
				}
				if( pProgressFunc->IsCancelled() || !pProgressFunc->Progress( num, denom ) ) {
					GlobalLog()->PrintEx( eLog_Event,
						"RenderFrameOfAnimation:: cancelled after pass %u/%u",
						passIdx+1, numPasses );
					frameCompleted = false;
					break;
				}
			}

			const bool isFinalPass = ( passIdx == numPasses - 1 );
			const bool runPreview  = isFinalPass || previewScheduler.ShouldRunPreview();

			if( runPreview ) {
				// Rebuild `image` from the accumulated progressive
				// state so each preview is cumulative across passes.
				{
					// L6e-1.1 — bracket via RAII.
					FrameStoreBulkBracket bracket( mFrameStore, image );
					progFilm.Resolve( image, GetAdaptiveShowMap(), GetAdaptiveTargetSamples(), pRect, resolveFieldParity );
				}

				IRasterImage& outputImage = GetIntermediateOutputImage( image, PreviewCompositionRegion() );
				ForEachRasterizerOutput([&]( IRasterizerOutput* output ) {
					output->OutputIntermediateImage( outputImage, pRect );
				});
				previewScheduler.MarkPreviewRan();
			}
		}

		// Ensure `image` carries the final progressive state even when
		// the loop exited early (cancellation) without a final preview,
		// skipping Resolve when cancelled before any pixel completed.
		if( progFilm.CountDone( 1, pRect ) > 0 ) {
			const int resolveFieldParity = ( field == FIELD_BOTH ) ? -1 : static_cast<int>( field );
			// L6e-1.1 — bracket via RAII.
			FrameStoreBulkBracket bracket( mFrameStore, image );
			progFilm.Resolve( image, GetAdaptiveShowMap(), GetAdaptiveTargetSamples(), pRect, resolveFieldParity );
		}

		// Normalize per-pixel AOV by progressive-film alpha sum so the
		// consumers see averaged aux samples regardless of how many
		// passes accumulated into each pixel.  Mirrors RasterizeScene's
		// progressive branch, restricted to the current parity for an
		// interlaced field so the other field is never normalized twice.
		// Pixels with zero alphaSum (no samples yet — pre-cancel) are left
		// at zero; the denoiser handles these via cleanAux fallback.
		if( pAOVBuffers ) {
			for( unsigned int y=0; y<height; y++ ) {
				if( field != FIELD_BOTH && ( y & 1u ) != static_cast<unsigned int>( field ) ) {
					continue;
				}
				for( unsigned int x=0; x<width; x++ ) {
					const ProgressivePixel& px = progFilm.Get( x, y );
					if( px.alphaSum > 0 ) {
						pAOVBuffers->Normalize( x, y, 1.0 / px.alphaSum );
					}
				}
			}
		}

		mProgressiveFilm = 0;
		mTotalProgressiveSPP = 0;

		// Leave mProgressBase at frameStartBase — caller advances by a
		// full frame's units after we return.
		mProgressBase = frameStartBase;
	}
	else
	{
		// Single-pass: PT/BDPT/MLT without explicit progressive config.
		// mProgressBase/Weight/Total were set by the caller (they may be
		// zero for legacy per-frame progress).
		frameCompleted = RenderFrameOfAnimationPass(
			RuntimeContext::PASS_NORMAL, pScene, pRect, field, image, time, seq,
			framedata );
	}

	// Post-render hook (symmetric with RasterizeScene).
	PostRenderCleanup();

	// Resolve filtered film for this frame.
	// When OIDN denoising is active, skip the resolve: OIDN is trained
	// on raw MC noise and the inline box-filtered estimate provides
	// the clean input it expects.  Mirrors RasterizeScene's gate.
	// The Clear() still runs unconditionally so the per-frame film
	// state doesn't carry stale data into the next animation frame.
	if( pFilteredFilm ) {
		// L6e-1.1 — bracket the full-image filter resolve via RAII.
		// pFilteredFilm->Clear() resets the FILM, not `image`, so it
		// stays outside the bracket scope.
		// Skip the resolve when show_adaptive_map is on — the
		// progressive resolve has already written the authoritative
		// heatmap to `image`; FilteredFilm carries beauty XYZ.
		if( !GetAdaptiveShowMap() ) {
			FrameStoreBulkBracket bracket( mFrameStore, image );
#ifdef RISE_ENABLE_OIDN
			if( !bDenoisingEnabled ) {
				pFilteredFilm->Resolve( image, pRect );
			}
#else
			pFilteredFilm->Resolve( image, pRect );
#endif
		}
		pFilteredFilm->Clear();
	}
	return frameCompleted;
}

void PixelBasedRasterizerHelper::RasterizeSceneAnimation(
	const IScene& pScene,
	const Scalar time_start,
	const Scalar time_end,
	const unsigned int num_frames,
	const bool do_fields,
	const bool invert_fields,
	const Rect* pRect,
	const unsigned int* specificFrame,
	IRasterizeSequence* pRasterSequence
	) const
{
	mLastRenderCompleted.store(false,std::memory_order_release);
	if( pScene.HasTimeVaryingMedia() && gPreparedRenderDepth == 0u ) {
		GlobalLog()->PrintEasyError("time_varying_media_requires_prepared_animation");
		return;
	}
	FireOutputTopologyLease fireOutputTopologyLease(
		*this,pScene,FireRenderPreflightAuthorization::Render);
	if( num_frames == 0u ) {
		GlobalLog()->PrintSourceError(
			"PixelBasedRasterizerHelper::RasterizeSceneAnimation:: zero-frame animations are invalid",
			__FILE__,__LINE__);
		return;
	}
	// EXPRESSION MEMO (Utilities/ExpressionMemo.h).  THE BELT-AND-BRACES
	// BUMP: a render pass is starting, so whatever moved since the last
	// one -- an editor edit, an agent tool call, a geometry swap -- is
	// covered here even if it travelled through a seam the enumerated
	// mutation sites do not name.  Within the pass the scene is
	// immutable (docs/ARCHITECTURE.md), so nothing bumps again and the
	// tables stay warm for the whole frame.
	ExpressionMemo::Invalidate();

	// Snapshot once at entry — see PredictTimeToRasterizeScene.
	const ICamera* pCam = pScene.GetCamera();
	if( !pCam ) {
		GlobalLog()->PrintSourceError( "PixelBasedRasterizerHelper::RasterizeSceneAnimation:: Scene contains no camera!", __FILE__, __LINE__ );
		return;
	}
	AOVBufferUnwindGuard aovUnwindGuard( pAOVBuffers );
	RasterizerScopeExit renderScratch( [this]() {
		ReleaseRenderScopedPreviewResources();
	} );
	RasterizerScopeExit renderProgress( [this, base=mProgressBase, weight=mProgressWeight, total=mProgressTotal]() {
		mProgressBase = base;
		mProgressWeight = weight;
		mProgressTotal = total;
	} );

	// Acquire scene dimensions from the active Film.
	const IFilm* pFilm = pScene.GetFilm();
	const unsigned int width = pFilm->GetWidth();
	const unsigned int height = pFilm->GetHeight();
	ConfigureOutputRegion( pRect, width, height );
	const Scalar step_size = num_frames>1?(time_end-time_start)/Scalar(num_frames-1):0;

	// If there is no raster sequence, create a default one
	MortonRasterizeSequence* blocks = 0;
	RasterizerScopeExit blocksOwner( [&]() {
		safe_release( blocks );
	} );
	if( !pRasterSequence ) {
		unsigned int tileEdgeAnim = ComputeTileSize(
			width, height,
			static_cast<unsigned int>( HowManyThreadsToSpawn() ),
			8, 8, 64 );
		// L8 round 8 — align to FrameStore tile grid when the
		// FrameStore matches the render dims (workers will write
		// through `AsBeautyRasterImage`).  See
		// `AlignTileSizeToFrameStore` doc.
		if( mFrameStore &&
		    static_cast<unsigned int>( mFrameStore->Width()  ) == width &&
		    static_cast<unsigned int>( mFrameStore->Height() ) == height )
		{
			tileEdgeAnim = AlignTileSizeToFrameStore(
				tileEdgeAnim, static_cast<unsigned int>( mFrameStore->TileEdge() ) );
		}
		blocks = new MortonRasterizeSequence( tileEdgeAnim );
		pRasterSequence = blocks;
	}

	// L6e-1.1 — Acquire the render image via the helper so the
	// animation render path uses the canonical FrameStore beauty
	// view when one is available (same as the static path post-
	// L6c-1).  Pre-fix this allocated a fresh `RISERasterImage`
	// directly; the per-block bracketing in
	// `SPRasterizeSingleBlockOfAnimation` would then erroneously
	// fire `BeginTile/EndTile` on `mFrameStore` because its dim-
	// check (`image.GetWidth() == mFrameStore->Width()`) was true
	// (animation renders at the same dims as static), even though
	// the per-pixel writes landed in the local RISERasterImage,
	// NOT the FrameStore.  Direct L6e-2 observers would receive
	// `OnTileComplete` for tiles that were never modified.
	// Routing through `AcquireRenderImage` makes the image
	// genuinely the FrameStore view (when dims match) so the
	// bracketing fires for actual writes.
	IRasterImage* pImage = AcquireRenderImage( width, height );
	RasterizerScopeExit imageOwner( [&]() {
		if( pImage ) {
			ReleaseRenderImage( std::exchange(pImage,nullptr) );
		}
	} );

	// Allocate film buffer for wide-support pixel filter reconstruction
	safe_release( pFilteredFilm );
	safe_release( pFilteredScratch );
	if( UseFilteredFilm() ) {
		pFilteredFilm = new FilteredFilm( width, height );
		if( UsesFilteredPreviewScratch() ) {
			pFilteredScratch = new RISERasterImage( width, height, RISEColor( 0, 0, 0, 0 ) );
			// Same seeding as RasterizeScene: previews compose only the
			// delivered region, so the rest mirrors the image.
			Rect wholeImage( 0, 0, 0, 0 );
			if( ClampRegionToImage( 0, width, height, wholeImage ) ) {
				CopyRegion( *pImage, *pFilteredScratch, wholeImage );
			}
		}
	}

	// Get the ray caster ready to roll
	pCaster->AttachScene( &pScene );

	// Build any pending photon maps (deferred from scene parse).
	// Matches RasterizeScene: runs once before the render loop,
	// idempotent on re-entry.  The per-frame PrepareForRendering /
	// SetSceneTime calls below handle transform updates; photon maps
	// themselves aren't rebuilt per frame (that's a separate concern).
	// Gate the deferred shoot on the active rasterizer actually consuming photon
	// maps; PT/BDPT/VCM/MLT (own transport) leave the shoots pending (see header).
	if( ConsumesScenePhotonMaps() ) {
		if( IScenePriv* pScenePriv = dynamic_cast<IScenePriv*>( &const_cast<IScene&>( pScene ) ) ) {
			pScenePriv->BuildPendingPhotonMaps( pProgressFunc );
		}
	}

	const bool bHasKeyframedObjects = pScene.GetAnimator()->AreThereAnyKeyframedObjects();
	// The prepared (fire) path poses the nominal frame time through
	// SetPreparedNominalSceneTime.  A prepared render whose only time-varying
	// inputs are simulated meshes (simulation M3b) has no fire media and no
	// mutation freeze, so it keeps the ordinary SetSceneTime: photon maps
	// regenerate and the spatial structure (with its shutter sweep, which the
	// time-indexed motion blur needs) is not invalidated after it was built.
	const bool preparedNominalTime = gPreparedRenderDepth != 0u && pScene.HasTimeVaryingMedia();

	// Movie-wide progress accounting.  One RenderFrameOfAnimation
	// call processes numTilesPerPass tiles at `totalSPPPerFrame`
	// samples each; we call it once per frame (or twice per frame
	// in fields mode).  Sum across all calls gives a single 0..1
	// progress across the whole render instead of per-pass or per-
	// frame 0..100 cycles.
	const unsigned int total_frames = specificFrame?1:num_frames;
	unsigned int animRenderStartX, animRenderStartY, animRenderEndX, animRenderEndY;
	BoundsFromRect( animRenderStartX, animRenderStartY, animRenderEndX, animRenderEndY, pRect, width, height );
	const unsigned int animRenderPixelsX = animRenderEndX - animRenderStartX + 1;
	const unsigned int animRenderPixelsY = animRenderEndY - animRenderStartY + 1;
	unsigned int animTileEdge = ComputeTileSize(
		width, height,
		static_cast<unsigned int>( HowManyThreadsToSpawn() ),
		8, 8, 64 );
	// L8 round 8 — align to FrameStore tile grid (animation
	// driver loop's tile-count accounting).  Must match the
	// tile size used in `RenderFrameOfAnimation` for the per-pass
	// MortonRasterizeSequence — otherwise progress accounting
	// drifts vs the actual dispatch count.  See
	// `AlignTileSizeToFrameStore` doc.
	if( mFrameStore &&
	    static_cast<unsigned int>( mFrameStore->Width()  ) == width &&
	    static_cast<unsigned int>( mFrameStore->Height() ) == height )
	{
		animTileEdge = AlignTileSizeToFrameStore(
			animTileEdge, static_cast<unsigned int>( mFrameStore->TileEdge() ) );
	}
	const unsigned int animTilesX = ( animRenderPixelsX + animTileEdge - 1 ) / animTileEdge;
	const unsigned int animTilesY = ( animRenderPixelsY + animTileEdge - 1 ) / animTileEdge;
	const unsigned int animNumTilesPerPass = animTilesX * animTilesY;
	const unsigned int totalSPPPerFrame = pSampling ? pSampling->GetNumSamples() : 1;
	const unsigned int animCalls = do_fields ? ( total_frames * 2u ) : total_frames;
	const double unitsPerCall = static_cast<double>( animNumTilesPerPass )
	                          * static_cast<double>( totalSPPPerFrame );
	const double totalProgressUnits = static_cast<double>( animCalls ) * unitsPerCall;
	double accumulatedProgress = 0;
	mProgressTotal  = totalProgressUnits;
	mProgressWeight = static_cast<double>( totalSPPPerFrame );

	// Cancellation note: the inner tile dispatcher breaks out of a
	// single frame when Progress() returns false, but it leaves a
	// partial image behind.  We poll Progress() here between frames
	// (and between fields) so we can (a) skip flushing that partial
	// image to outputs — important for the MOV writer, which would
	// otherwise get a corrupt tail frame — and (b) break out of the
	// animation loop entirely instead of churning through the
	// remaining frames.  The caller (e.g. RISEBridge::rasterizeAnimation)
	// still runs finalize() on the MOV writer after we return.
	bool cancelled = false;
	for( unsigned int i=0; i<total_frames && !cancelled; i++ )
	{
		const unsigned int currentFrameIndex = specificFrame ? *specificFrame : i;

		// The frame's sample pattern (AnimationSampleSeed, docs/RENDERING_INTEGRATORS.md
		// "Animation frames"): a deterministic function of the frame index -- the same
		// every frame (`fixed`, the default: the steadiest noise) or independent per frame
		// (`frame`) -- in place of the libc rand() stream a still render draws its tile
		// seeds from.
		{
			const bool fixedPattern = GetAnimationTemporalConfig().sampleSeed == AnimationSampleSeed::Fixed;
			const unsigned int salt = fixedPattern ? 0u : DeriveSeed( 0xA41F7u, currentFrameIndex );
			mSampleSeedSalt = fixedPattern ? 0u : ( salt ? salt : 1u );
			// SobolSamplerTestHooks::ValueSalt (0 outside tests) separates the
			// salted replicates statistical tests render, as it does for the
			// Sobol values themselves.
			mTileSeedState = DeriveSeed( 0x5EEDu ^ SobolSamplerTestHooks::ValueSalt().load( std::memory_order_relaxed ),
				fixedPattern ? 0ull : 1ull + currentFrameIndex );
			mDeterministicTileSeeds = true;
		}
		RasterizerScopeExit frameSeedScope( [this]() {
			mSampleSeedSalt = 0;
			mDeterministicTileSeeds = false;
		} );
#ifdef RISE_ENABLE_OIDN
		const unsigned int fallbackSPP = GetDenoiseAOVSamplesPerPixel();
#else
		const unsigned int fallbackSPP = 1;
#endif
		AOVBuffers::Plan interlacedFallbackPlan( false, false, false );
		Scalar fallbackNominalTime = time_start;
		if( do_fields ) {
			// Render to fields
			Scalar curtime_upper = time_start + Scalar(specificFrame?(*specificFrame):i)*step_size;
			Scalar curtime_lower = curtime_upper + step_size/2;

			// Upper field
			// Rebuild spatial structure after transforms update but before
			// SetSceneTime, which regenerates photon maps via ray tracing.
			PrepareSceneForFrame( pScene, curtime_upper, bHasKeyframedObjects, width, height );
			if( preparedNominalTime ) SetPreparedNominalSceneTime(pScene,curtime_upper);
			else pScene.SetSceneTime(curtime_upper);
			if( !AppendEvaluatedCameraState(mFrameStore,*pCam,currentFrameIndex,
				curtime_upper,invert_fields ? "lower" : "upper") ) {
				cancelled = true;
				break;
			}
			GlobalLog()->PrintEx( eLog_Event, "Rasterizing field %u of %u", (specificFrame?*specificFrame:i)*2 +1, num_frames*2 );
			mProgressBase = accumulatedProgress;
			const bool upperCompleted = RenderFrameOfAnimation(
				pScene, pRect,
				do_fields?(invert_fields?FIELD_LOWER:FIELD_UPPER):FIELD_BOTH,
				*pImage, curtime_upper, *pRasterSequence, true );
			accumulatedProgress += unitsPerCall;

			// If the user cancelled during the upper field, don't
			// render the lower field — the partial image here never
			// gets flushed.
			if( !upperCompleted || ( pProgressFunc &&
				( !pProgressFunc->Progress( accumulatedProgress, totalProgressUnits ) ||
				  pProgressFunc->IsCancelled() ) ) ) {
				GlobalLog()->PrintEx( eLog_Event, "Animation cancelled during frame %u of %u; skipping remaining frames", (specificFrame?*specificFrame:i)+1, num_frames );
				cancelled = true;
				break;
			}
			// A fallback retrace must observe the same animated scene state as
			// the field whose beauty rows it describes. Capture the missing
			// producer plan once, then fill only this field's parity before
			// advancing the animator to the lower-field time.
			if( pAOVBuffers ) {
				interlacedFallbackPlan = pAOVBuffers->MissingPlan();
				if( interlacedFallbackPlan.Any() ) {
					// Motion-blur/scanning samples mutate the animator while rendering.
					// Restore the deterministic nominal field state before the bounded
					// fallback. The fallback deliberately does not replay the beauty
					// pass's temporal sample distribution (AGENT_PERCEPTION.md).
					PrepareSceneForFrame( pScene, curtime_upper, bHasKeyframedObjects, width, height, false );
					if( preparedNominalTime ) SetPreparedNominalSceneTime(pScene,curtime_upper);
					else pScene.SetSceneTime(curtime_upper);
					const FIELD upperField = invert_fields ? FIELD_LOWER : FIELD_UPPER;
					CollectFirstHitAOVRows( pScene, *pCaster, *pAOVBuffers,
						interlacedFallbackPlan, static_cast<unsigned int>( upperField ), 2,
						fallbackSPP, mDenoisingPrefilter, pRect );
				}
			}

			// Lower field
			PrepareSceneForFrame( pScene, curtime_lower, bHasKeyframedObjects, width, height );
			if( preparedNominalTime ) SetPreparedNominalSceneTime(pScene,curtime_lower);
			else pScene.SetSceneTime(curtime_lower);
			if( pScene.GetObjects() ) pScene.GetObjects()->PrepareForRendering();
			if( !AppendEvaluatedCameraState(mFrameStore,*pCam,currentFrameIndex,
				curtime_lower,invert_fields ? "upper" : "lower") ) {
				cancelled = true;
				break;
			}
			GlobalLog()->PrintEx( eLog_Event, "Rasterizing field %u of %u", (specificFrame?*specificFrame:i)*2+1 +1, num_frames*2 );
			mProgressBase = accumulatedProgress;
			const bool lowerCompleted = RenderFrameOfAnimation(
				pScene, pRect,
				do_fields?((invert_fields?FIELD_UPPER:FIELD_LOWER)):FIELD_BOTH,
				*pImage, curtime_lower, *pRasterSequence, false );
			accumulatedProgress += unitsPerCall;
			if( !lowerCompleted ) {
				cancelled = true;
				break;
			}
			if( pAOVBuffers && interlacedFallbackPlan.Any() ) {
				// RenderFrameOfAnimation may leave the animator at its final
				// exposure sample. Re-establish the nominal lower-field state.
				PrepareSceneForFrame( pScene, curtime_lower, bHasKeyframedObjects, width, height, false );
				if( preparedNominalTime ) SetPreparedNominalSceneTime(pScene,curtime_lower);
				else pScene.SetSceneTime(curtime_lower);
				const FIELD lowerField = invert_fields ? FIELD_UPPER : FIELD_LOWER;
				CollectFirstHitAOVRows( pScene, *pCaster, *pAOVBuffers,
					interlacedFallbackPlan, static_cast<unsigned int>( lowerField ), 2,
					fallbackSPP, mDenoisingPrefilter, pRect );
			}
		} else {
			// Render to frames
			const Scalar curtime = time_start + Scalar(specificFrame?(*specificFrame):i)*step_size;
			fallbackNominalTime = curtime;
			// Rebuild spatial structure after transforms update but before
			// SetSceneTime, which regenerates photon maps via ray tracing.
			PrepareSceneForFrame( pScene, curtime, bHasKeyframedObjects, width, height );
			if( preparedNominalTime ) SetPreparedNominalSceneTime(pScene,curtime);
			else pScene.SetSceneTime(curtime);
			if( pScene.GetObjects() ) pScene.GetObjects()->PrepareForRendering();
			if( !AppendEvaluatedCameraState(mFrameStore,*pCam,currentFrameIndex,
				curtime,"both") ) {
				cancelled = true;
				break;
			}
			GlobalLog()->PrintEx( eLog_Event, "Rasterizing frame %u of %u", (specificFrame?*specificFrame:i) +1, num_frames );

			mProgressBase = accumulatedProgress;
			const bool frameCompleted = RenderFrameOfAnimation(
				pScene, pRect, FIELD_BOTH, *pImage, curtime, *pRasterSequence, true );
			accumulatedProgress += unitsPerCall;
			if( !frameCompleted ) {
				cancelled = true;
				break;
			}
		}

		// If the user cancelled during this frame, skip the flush so
		// the MOV writer doesn't receive a partial tail frame, and
		// break out of the loop.  This is intentionally STRICTER than
		// RasterizeScene's cancel-still-denoises behaviour: an
		// animation has multi-frame coordination concerns (consistent
		// quality across frames, MOV writer expecting complete tail
		// frames) where a half-rendered + half-denoised frame is worse
		// than no frame at all.  The caller (e.g. RISEBridge) finalizes
		// the MOV writer after we return so the prior completed frames
		// play back correctly.
		if( pProgressFunc &&
			( !pProgressFunc->Progress( accumulatedProgress, totalProgressUnits ) ||
			  pProgressFunc->IsCancelled() ) ) {
			GlobalLog()->PrintEx( eLog_Event, "Animation cancelled during frame %u of %u; skipping remaining frames", (specificFrame?*specificFrame:i)+1, num_frames );
			cancelled = true;
			break;
		}

		// After every completed frame, flush to outputs.  When
		// denoising is enabled (and AOVs were accumulated), run OIDN
		// per frame and emit both the raw and denoised variants so
		// file outputs that distinguish them (via _denoised suffix)
		// match the still-image behaviour.  See docs/OIDN.md decision
		// log (2026-04-29 animation denoise).
		const unsigned int frameIdx = specificFrame?*specificFrame:i;
		if( pAOVBuffers ) {
			if( !do_fields && pAOVBuffers->NeedsFallback() ) {
				// As with fields above, motion-blur/scanning samples can leave the
				// animator at an arbitrary sample time. The bounded fallback is a
				// deterministic nominal-frame approximation, not temporal replay.
				PrepareSceneForFrame( pScene, fallbackNominalTime, bHasKeyframedObjects, width, height, false );
				if( preparedNominalTime ) SetPreparedNominalSceneTime(pScene,fallbackNominalTime);
				else pScene.SetSceneTime(fallbackNominalTime);
				CollectFirstHitAOVs( pScene, *pCaster, *pAOVBuffers, fallbackSPP,
					mDenoisingPrefilter, pRect );
			}
			PropagateAOVsToFrameStore_( *pAOVBuffers, pRect );
			pAOVBuffers->ReleaseDepthStorage();
		}
#ifdef RISE_ENABLE_OIDN
		// Skip denoise pass entirely when show_adaptive_map is on —
		// see RasterizeScene's matching gate for the rationale.
		if( bDenoisingEnabled && pAOVBuffers && ShouldDenoise() && !GetAdaptiveShowMap() ) {
			FlushPreDenoisedToOutputs( *pImage, pRect, frameIdx );
			{
				// L6e-1.1 — bracket the full-image OIDN denoise via RAII.
				FrameStoreBulkBracket bracket( mFrameStore, *pImage );
				const double renderElapsedSeconds = GetRenderElapsedSeconds();
				OnBeforeDenoise( renderElapsedSeconds );
				if( !pRect && !do_fields &&
					GetAnimationTemporalConfig().filter != AnimationTemporalFilter::None ) {
					DenoiseAnimationFrame( pScene, *pImage, width, height, frameIdx );
				} else if( pRect ) {
					mDenoiser->ApplyDenoiseRegion( *pImage, *pAOVBuffers, width, height,
						pRect->left, pRect->top, pRect->right, pRect->bottom,
						mDenoisingQuality, mDenoisingDevice, mDenoisingPrefilter,
						EstimateDenoiseWorkPerMegapixel() );
				} else {
					mDenoiser->ApplyDenoise( *pImage, *pAOVBuffers, width, height,
						mDenoisingQuality, mDenoisingDevice, mDenoisingPrefilter,
						EstimateDenoiseWorkPerMegapixel() );
				}
			}
			FlushDenoisedToOutputs( *pImage, pRect, frameIdx );
		} else {
			FlushToOutputs( *pImage, pRect, frameIdx );
		}
#else
		FlushToOutputs( *pImage, pRect, frameIdx );
#endif
		if( i+1u < total_frames ) {
			// Clear only between frames. The terminal frame is the canonical
			// FrameStore snapshot used by the GUI and later Save As operations.
			FrameStoreBulkBracket bracket( mFrameStore, *pImage );
			pImage->Clear( RISEColor(0,0,0,0), pRect );
		}
	}

	// Reset progress-weighting state.
	mProgressBase = mProgressWeight = mProgressTotal = 0;

	RISE_PROFILE_REPORT(GlobalLog());

	if( blocks ) {
		safe_release( blocks );
		blocks = 0;
	}

	safe_release( pFilteredFilm );
	pFilteredFilm = 0;
	safe_release( pFilteredScratch );
	pFilteredScratch = 0;
	imageOwner.Run();
	// Match the still-image lifetime: depth is perception-only and released
	// even when OIDN retains its own albedo/normal scratch pair.
	if( pAOVBuffers ) pAOVBuffers->ReleaseDepthStorage();
#ifdef RISE_ENABLE_OIDN
	if( !bDenoisingEnabled ) {
#endif
		delete pAOVBuffers;
		pAOVBuffers = 0;
#ifdef RISE_ENABLE_OIDN
	}
#endif
	mLastRenderCompleted.store(!cancelled,std::memory_order_release);
	aovUnwindGuard.Dismiss();
}

#ifdef RISE_ENABLE_OIDN
namespace
{
	// First-hit surface AOV guides walk through participating media (global media
	// and null-boundary or fire medium containers) to the static surface or sky
	// behind them, leaving the geometry gate blind to volumetric motion.
	bool SceneHasBlindMediumGuides( const IScene& scene )
	{
		if( scene.GetGlobalMedium() != 0 ) return true;
		const IObjectManager* objects = scene.GetObjects();
		if( !objects ) return false;
		struct Collector : public IEnumCallback<const char*>
		{
			const IObjectManager& objects;
			bool found = false;
			explicit Collector( const IObjectManager& src ) : objects( src ) {}
			bool operator()( const char* const& name ) override
			{
				const IObject* obj = objects.GetItem( name );
				const IMedium* med = obj ? obj->GetInteriorMedium() : 0;
				if( med && ( obj->GetMaterial() == 0 || med->IsFireMedium() ) ) {
					found = true;
					return false;
				}
				return true;
			}
		} collector( *objects );
		objects->EnumerateItemNames( collector );
		return collector.found;
	}
}

void PixelBasedRasterizerHelper::DenoiseAnimationFrame(
	const IScene& scene,
	IRasterImage& image,
	const unsigned int width,
	const unsigned int height,
	const unsigned int frameIndex
	) const
{
	// Temporal stabilisation (AnimationTemporalFilter::Smooth; TemporalStabilizer.h,
	// docs/RENDERING_INTEGRATORS.md "Animation frames").  The frame is denoised on
	// its own; that result is both the colour gate's view of what the pixel shows
	// now and the frame averaged into the history.  (Averaging the noisy frames
	// before OIDN instead was measured and lost: OIDN turns each new frame's rare
	// bright paths into blotches even at 1/8 weight.)
	const AnimationTemporalConfig& temporal = GetAnimationTemporalConfig();
	mDenoiser->ApplyDenoise( image, *pAOVBuffers, width, height,
		mDenoisingQuality, mDenoisingDevice, mDenoisingPrefilter,
		EstimateDenoiseWorkPerMegapixel() );
	std::vector<float> result( static_cast<std::size_t>( width ) * height * 3 );
	OIDNDenoiser::ImageToFloatBuffer( image, result.data(), width, height );

	TemporalStabilizer::Settings settings;
	settings.historyFrames = temporal.historyFrames;
	settings.tolerance = static_cast<float>( temporal.tolerance );
	settings.guidesBlind = SceneHasBlindMediumGuides( scene );
	mTemporalStabilizer.BeginFrame( temporal.sequenceSerial, frameIndex, width, height,
		result.data(), pAOVBuffers->GetAlbedoPtr(), pAOVBuffers->GetNormalPtr(), settings );
	const TemporalStabilizer::FrameStats& stats = mTemporalStabilizer.Stats();

	mTemporalStabilizer.Accumulate( result.data() );
	OIDNDenoiser::FloatBufferToImage( result.data(), image, width, height );
	mTemporalStabilizer.SetReference( result.data() );
	GlobalLog()->PrintEx( eLog_Event,
		"Temporal smooth: frame %u, %s, mean history %.2f frames, %.1f%% of pixels fully kept",
		frameIndex, stats.hadHistory ? "continuing" : "new sequence",
		stats.meanHistory, 100.0 * stats.openFraction );
}
#endif

void PixelBasedRasterizerHelper::RasterizeSceneAnimationPrepared(
	const IScene& scene, const Scalar timeStart, const Scalar timeEnd,
	const unsigned int frameCount, const bool fields, const bool invertFields,
	IRenderPreparationController& controller, const Rect* rect,
	const unsigned int* specificFrame, IRasterizeSequence* sequence ) const
{
	mLastRenderCompleted.store(false,std::memory_order_release);
	if( !specificFrame || frameCount == 0u || *specificFrame >= frameCount ) {
		GlobalLog()->PrintEasyError(
			"prepared time-varying animation requires one selected frame");
		return;
	}
	const Scalar nominal = frameCount > 1u ? timeStart+(timeEnd-timeStart)*
		(Scalar(*specificFrame)/Scalar(frameCount-1u)) : timeStart;
	if( !PrepareAndFreeze(scene,*pCaster,nominal,rect,FIELD_BOTH,controller) ) return;
	PreparedInvocationScope prepared;
	try { RasterizeSceneAnimation(scene,timeStart,timeEnd,frameCount,fields,
		invertFields,rect,specificFrame,sequence); }
	catch( ... ) { ReleasePreparedFreeze(controller); throw; }
	if( !ReleasePreparedFreeze(controller) )
		mLastRenderCompleted.store(false,std::memory_order_release);
}

// Default IRasterImage acquisition: persistent buffer reused across
// RasterizeScene calls.  All rasterizers benefit:
//   - Interactive viewport: cancel-restart loop reuses previous
//     pixels so cancelled passes degrade gracefully.
//   - Production: GetLastRenderedImage() can serve the buffer to a
//     "save image" feature without re-rendering.
//
// On dimension change (rare for production, common for interactive
// preview-scale stepping) the buffer is reallocated at the new size;
// the previous content is discarded.  On first call the buffer is
// allocated fresh, zero-initialized.
//
// PrepareImageForNewRender (production) clears the buffer to a
// random pastel before each pass so the persistent state is wiped
// before the new render fills it.  Interactive subclasses override
// to skip the clear so previous content shows through.
IRasterImage* PixelBasedRasterizerHelper::AcquireRenderImage( unsigned int width, unsigned int height ) const
{
	// L6c — prefer the canonical FrameStore beauty channel (via the
	// `BeautyRasterImageView` shim) when one has been provided AND
	// its dims match the requested render dims.  Effect: per-pixel
	// `image.SetPEL(x, y, c)` calls in `SPRasterizeSingleBlock` write
	// DIRECTLY into the FrameStore's row-major beauty storage (a
	// `Channel<RISEPel>` indexed `data_[y*width + x]` per
	// Channel.h:130) instead of allocating a separate
	// `RISERasterImage` per render.
	//
	// The legacy `OutputImage → FrameSink → CopyTileFromRasterImage`
	// path stays active.  At L6c-1 the rasterizer's `mFrameStore`
	// and the bridge VFS / FileRasterizerOutput's per-output
	// FrameStore are DIFFERENT instances, so FrameSink performs a
	// real cross-store copy (rasterizer.beauty → output.beauty)
	// that fires the per-tile `BeginTile/EndTile` observer dispatch
	// on the OUTPUT-side store — that's what GUI viewports and
	// `FileEncoderObserver` consume for repaint / disk-write
	// notification.  L6e collapses the bridge VFS into the
	// rasterizer's mFrameStore (single store, observer pinned to
	// the canonical), and L6f retires the redundant FrameSink copy
	// once observers move to direct FrameStore subscription.
	//
	// SPRasterizeSingleBlock brackets block writes on `mFrameStore`
	// with `BeginTile`/`EndTile` so concurrent UI repaints never
	// observe torn tile writes.
	//
	// The FrameStore view's `addref` / `release` forward to the
	// owning FrameStore (see FrameStore.cpp:78-80), so the existing
	// AcquireRenderImage / ReleaseRenderImage refcount accounting
	// is preserved.
	//
	// Fallback to mPersistentImage when:
	//   * `mFrameStore` is null (Job didn't allocate one — typically
	//     because no active camera at construction time AND no
	//     post-load push has happened yet, e.g. test rasterizers
	//     constructed via `RISE_API_Create*Rasterizer` directly
	//     without a Job); OR
	//   * FrameStore dims differ from the requested render dims
	//     (e.g. `InteractivePelRasterizer` rendering at a preview-
	//     scale subset of the camera's full resolution).
	//
	// **NOTE:** BDPT and VCM rasterizers do NOT call
	// `AcquireRenderImage` — they allocate fresh `RISERasterImage`
	// instances inside their own `RasterizeScene` overrides
	// (BDPTRasterizerBase.cpp:803, VCMRasterizerBase similar).
	// L6c-1 therefore only impacts the PT / pixelpel /
	// pixelintegratingspectral / interactive / MLT path that flows
	// through `PixelBasedRasterizerHelper::RasterizeScene`.  L6d
	// folds the others in.
	if( mFrameStore ) {
		const unsigned int fsW =
			static_cast<unsigned int>( mFrameStore->Width() );
		const unsigned int fsH =
			static_cast<unsigned int>( mFrameStore->Height() );
		if( fsW == width && fsH == height ) {
			IRasterImage& view = mFrameStore->AsBeautyRasterImage();
			view.addref();  // forwards to FrameStore::addref
			return &view;
		}
	}

	// Phase 1 fallback (mPersistentImage path).
	if( !mPersistentImage || mPersistentW != width || mPersistentH != height ) {
		safe_release( mPersistentImage );
		mPersistentImage = new RISERasterImage( width, height, RISEColor( 0, 0, 0, 0 ) );
		GlobalLog()->PrintNew( mPersistentImage, __FILE__, __LINE__, "persistent-image" );
		mPersistentW = width;
		mPersistentH = height;
	}
	// Hand a counted reference to the caller; the matching
	// ReleaseRenderImage drops it.  Our own persistent reference
	// (refcount 1 from `new`) keeps the image alive for the full
	// rasterizer lifetime.
	mPersistentImage->addref();
	return mPersistentImage;
}

// L7 — Thin wrapper delegating to the free utility in
// FrameStore.cpp.  Kept as a member for source compatibility with
// the existing call sites in this file (RasterizeScene + animation
// + BDPT subclass via inheritance).  L7 follow-up extracted the
// real implementation so MLTRasterizer (which doesn't inherit from
// PixelBasedRasterizerHelper) can use the same logic.  See
// `RISE::Implementation::PropagateAOVsToFrameStore` in FrameStore.h
// for the contract.
void PixelBasedRasterizerHelper::PropagateAOVsToFrameStore_(
	const AOVBuffers& aov,
	const Rect* region
	) const
{
	RISE::Implementation::PropagateAOVsToFrameStore( mFrameStore, aov, region );
}

void PixelBasedRasterizerHelper::ReleaseRenderImage( IRasterImage* pImage ) const
{
	// Drop the addref AcquireRenderImage handed to the caller; the
	// persistent reference keeps the image alive across calls.
	safe_release( pImage );
}

// L6e-1.1 — Full-image bulk-write bracketing has been hoisted to the
// `Implementation::FrameStoreBulkBracket` RAII guard in FrameStore.h.
// Use it at every full-image write site (Resolve / Clear / Denoise /
// SplatFilm composition).  See its header doc for the contract.

// Default per-render entry: clear to a random pastel (debug visual —
// uncovered tiles stand out) and fire OutputIntermediateImage so any
// observer sees the "render started" signal.  Interactive subclasses
// override to skip both: the previous frame's pixels remain visible
// while new tiles render in place, eliminating cancel-restart flashes.
void PixelBasedRasterizerHelper::PrepareImageForNewRender( IRasterImage& img, const Rect* pRect ) const
{
	{
		// L6e-1.1 — bracket the bulk Clear via RAII so an exception
		// thrown by `Clear` (extremely unlikely for a primitive
		// memset-shaped op, but principled) still releases all tile
		// locks.  No-op when `img` isn't the FrameStore beauty view.
		FrameStoreBulkBracket bracket( mFrameStore, img );
		// GlobalRNG is fine here — single-threaded prelude.
		// Draws hoisted: argument evaluation order is unspecified (Clang L->R, MSVC R->L).
		const double xiU = GlobalRNG().CanonicalRandom();
		const double xiV = GlobalRNG().CanonicalRandom();
		const double xiW = GlobalRNG().CanonicalRandom();
		img.Clear( RISEColor(
			xiU*0.6+0.3,
			xiV*0.6+0.3,
			xiW*0.6+0.3,
			1.0 ), pRect );
	}

	ForEachRasterizerOutput([&]( IRasterizerOutput* output ) {
		output->OutputIntermediateImage( img, pRect );
	});
}

// Default tile-dispatch order: Morton (Z-curve), starting upper-left.
// Production rasterizers don't care because they always render to
// completion — the order only affects which tiles populate the
// framebuffer first.  Interactive subclasses override to return
// centre-out so partial buffers from cancelled passes have useful
// content in the middle of the frame.
IRasterizeSequence* PixelBasedRasterizerHelper::CreateDefaultRasterSequence( unsigned int tileEdge ) const
{
	return new MortonRasterizeSequence( tileEdge );
}

// L6f — Frame-complete signaling moves into the rasterizer.
//
// Pre-L6f, `MarkFrameComplete` / `MarkPreDenoiseComplete` /
// `MarkDenoiseComplete` on the FrameStore was driven by
// `FrameSink::Output*Image` (legacy IRasterizerOutput → FrameStore
// adapter).  That worked when the VFS owned a separate internal
// FrameStore (FrameSink fed it), but post-L6e-2 the VFS observes
// the rasterizer's CANONICAL `mFrameStore` directly — and the
// legacy IRasterizerOutput chain becomes redundant for that
// signaling.
//
// Post-L6f, the rasterizer fires the Mark* events on its own
// `mFrameStore` AFTER the legacy IRasterizerOutput dispatch so:
//
//   * Legacy IRasterizerOutput consumers (FileRasterizerOutput,
//     callback sinks, FrameSink-backed VFS instances in
//     internal-managed mode) see `OutputImage` first, do their work
//     (file write, internal-FrameStore copy + own-MarkFrameComplete).
//
//   * THEN the rasterizer's `MarkFrameComplete` fires on the
//     CANONICAL FrameStore.  Direct FrameStore observers (post-L6e-2
//     bound VFS, FileEncoderObserver) receive it from the rasterizer
//     side, NOT from the IRasterizerOutput chain.
//
//   * VFS in bound mode is now a no-op for `OutputImage` — the
//     rasterizer-side Mark* is the sole frame-complete signal.
//     See `ViewportFrameStore::OutputImage`'s post-L6f short-
//     circuit.
//
// `mFrameStore` is null for MLT (which opted out of the FrameStore
// push via `AcceptsFrameStorePush()`); the null-check below is the
// degenerate-case guard.

void PixelBasedRasterizerHelper::FlushToOutputs( const IRasterImage& img, const Rect* rcRegion, const unsigned int frame ) const
{
	WithRetainedRasterizerOutputs([&]( const RasterizerOutputListType& outputs ) {
		for( IRasterizerOutput* output : outputs ) {
			output->OutputImage( img, rcRegion, frame );
			ValidateFireOutputLeaseState();
		}
		ValidateFireOutputLeaseState();
		if( mFrameStore ) mFrameStore->MarkFrameComplete( frame );
	});
}

void PixelBasedRasterizerHelper::FlushPreDenoisedToOutputs( const IRasterImage& img, const Rect* rcRegion, const unsigned int frame ) const
{
	WithRetainedRasterizerOutputs([&]( const RasterizerOutputListType& outputs ) {
		for( IRasterizerOutput* output : outputs ) {
			output->OutputPreDenoisedImage( img, rcRegion, frame );
			ValidateFireOutputLeaseState();
		}
		ValidateFireOutputLeaseState();
		if( mFrameStore ) mFrameStore->MarkPreDenoiseComplete( frame );
	});
}

void PixelBasedRasterizerHelper::FlushDenoisedToOutputs( const IRasterImage& img, const Rect* rcRegion, const unsigned int frame ) const
{
	WithRetainedRasterizerOutputs([&]( const RasterizerOutputListType& outputs ) {
		for( IRasterizerOutput* output : outputs ) {
			output->OutputDenoisedImage( img, rcRegion, frame );
			ValidateFireOutputLeaseState();
		}
		ValidateFireOutputLeaseState();
		if( mFrameStore ) mFrameStore->MarkDenoiseComplete( frame );
	});
}

// Our own functions
void PixelBasedRasterizerHelper::SetProgressiveConfig( const ProgressiveConfig& config )
{
	progressiveConfig = config;
	if( progressiveConfig.samplesPerPass == 0 ) {
		progressiveConfig.samplesPerPass = 1;
	}
}

void PixelBasedRasterizerHelper::SubSampleRays( ISampling2D* pSampling_, IPixelFilter* pPixelFilter_ )
{
	if( pSampling_ )
	{
		safe_release( pSampling );

		pSampling = pSampling_;
		pSampling->addref();

		// Model-B F2 slice S4 fold-in (P3): defensive no-op insurance --
		// no caller reaches here with a stash still parked (a real kernel
		// author always calls this BEFORE any SetSampleCountOverride, or
		// AFTER the override cycle has already restored/cleared the
		// stash), but a future caller that installs a fresh kernel while
		// SetSampleCountOverride's stash is still outstanding would
		// otherwise leak the stashed reference AND leave a dangling
		// stash for a later samples>1 restore to wrongly reinstall over
		// this freshly-authored kernel.  Clearing it here makes "a fresh
		// SubSampleRays always wins" true unconditionally instead of
		// true-by-absence-of-callers-that-violate-it.
		safe_release( pSamplingStashedByOverride );
		pSamplingStashedByOverride = 0;
	}

	if( pPixelFilter_ )
	{
		safe_release( pPixelFilter );

		if( pSampling ) {
			pPixelFilter = pPixelFilter_;
			pPixelFilter->addref();
		}
	}
}

// Model-B F2 S3 fix round (P1) -- see the header doc for the full contract
// and the worked double-override sequences.  `samples` < 1 is a no-op
// (never applied); `samples` == 1 STASHES a live `pSampling` into
// `pSamplingStashedByOverride` (ownership transfer, not a fresh release)
// instead of releasing it outright, so the kernel TYPE survives the
// "null == implicit 1 SPP" convention this branch still honours for the
// render path itself; `samples` > 1 mutates the EXISTING kernel in place
// when one is already installed (preserves the scene-authored kernel
// TYPE), else REINSTALLS a stashed kernel when one is parked (the restore-
// after-a-1-override path -- this is the P1 fix), else installs a fresh
// MultiJittered kernel (mirrors InteractivePelRasterizer::SetSampleCount's
// own from-scratch choice) only when neither a live kernel nor a stash is
// available.
bool PixelBasedRasterizerHelper::SetSampleCountOverride( int samples )
{
	if( samples < 1 ) return false;

	if( samples == 1 )
	{
		if( pSampling )
		{
			// Ownership transfer: `pSampling` already holds our one
			// reference; move it to the stash without addref/release so
			// GetSampleCountOverride's "null pSampling == 1 SPP" read
			// stays honest while a stash is outstanding.  The
			// safe_release just below is a DEFENSIVE no-op, unreachable
			// in the current call graph: this branch only fires when
			// `pSampling` itself is non-null, and every path that parks
			// a stash first drains `pSampling` to null (see the
			// samples>1 branches below), so a pre-existing stash can
			// never coexist with a live `pSampling` by the time control
			// reaches here.  Kept as insurance against a future caller
			// that reaches this branch with both non-null.
			safe_release( pSamplingStashedByOverride );
			pSamplingStashedByOverride = pSampling;
			pSampling = 0;
		}
		return true;
	}

	if( pSampling )
	{
		pSampling->SetNumSamples( static_cast<unsigned int>( samples ) );
		return true;
	}

	if( pSamplingStashedByOverride )
	{
		// P1 fix: reinstall the stashed kernel instead of silently
		// constructing a fresh MultiJittered one -- this is what
		// recovers the ORIGINAL kernel type across a
		// samples=N -> samples=1 -> samples=M restore sequence.
		// Ownership transfers back to `pSampling`; no addref/release
		// needed since the stash already held the only reference.
		pSampling = pSamplingStashedByOverride;
		pSamplingStashedByOverride = 0;
		pSampling->SetNumSamples( static_cast<unsigned int>( samples ) );
		return true;
	}

	ISampling2D* pNewSampling = 0;
	RISE_API_CreateMultiJitteredSampling2D( &pNewSampling, 1.0, 1.0 );
	if( !pNewSampling ) return false;   // defensive -- the factory is not documented to fail, but never crash on a null return
	pNewSampling->SetNumSamples( static_cast<unsigned int>( samples ) );
	SubSampleRays( pNewSampling, 0 );
	pNewSampling->release();   // SubSampleRays addref'd its own copy
	return true;
}

int PixelBasedRasterizerHelper::GetSampleCountOverride() const
{
	return pSampling ? static_cast<int>( pSampling->GetNumSamples() ) : 1;
}
