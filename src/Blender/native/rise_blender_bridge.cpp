#include "rise_blender_bridge.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <limits>
#include <stdexcept>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_set>
#include <vector>
#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

#include <RISE_API.h>
#include <Parsers/ChunkParserRegistry.h>
#include <Parsers/ChunkDescriptor.h>
#include <Utilities/DiskFileWriteBuffer.h>
#include <Utilities/MediaPathLocator.h>
#include <Interfaces/IFunction2DManager.h>
#include <Interfaces/IGeometryManager.h>
#include <Interfaces/ILog.h>
#include <Interfaces/IJobPriv.h>
#include <Interfaces/IRasterizer.h>
#include <Interfaces/IRasterizerOutput.h>
#include <Interfaces/IJobRasterizerOutput.h>
#include <Interfaces/ILightManager.h>
#include <Interfaces/IMaterialManager.h>
#include <Interfaces/IMedium.h>
#include <Interfaces/IObjectPriv.h>
#include <Interfaces/IPainter.h>
#include <Interfaces/IPainterManager.h>
#include <Interfaces/IPhaseFunction.h>
#include <Interfaces/IScalarPainter.h>
#include <Interfaces/IScalarPainterManager.h>
#include <Interfaces/IScenePriv.h>
#include <Interfaces/IShaderManager.h>
#include <Interfaces/ITriangleMeshGeometry.h>
#include <Interfaces/IProgressCallback.h>
#include <Managers/GenericManager.h>
#include <Rendering/AOVBuffers.h>
#include <Scene.h>
#include <Rendering/InteractivePelRasterizer.h>
#include <Shaders/AdvancedShaderWiring.h>
#include <Utilities/AdaptiveSamplingConfig.h>
#include <Utilities/Math3D/Math3D.h>
#include <Utilities/OidnConfig.h>
#include <Utilities/PathGuidingField.h>
#include <Utilities/ProgressiveConfig.h>
#include <Utilities/RenderETAEstimator.h>
#include <Utilities/SMSConfig.h>
#include <Utilities/SpectralConfig.h>
#include <Utilities/StabilityConfig.h>

#ifdef RISE_BLENDER_ENABLE_OPENVDB
#include <openvdb/openvdb.h>
#include <openvdb/io/File.h>
#endif

namespace
{
	const char* kShaderName = "rise_blender_surface";
	const double kPi = 3.14159265358979323846;

	template<typename T>
	T clamp_value( const T value, const T low, const T high )
	{
		return std::min( high, std::max( low, value ) );
	}

	void write_error( char* buffer, const size_t size, const char* message )
	{
		if( !buffer || size == 0 ) {
			return;
		}

		std::snprintf( buffer, size, "%s", message ? message : "Unknown error" );
		buffer[size-1] = 0;
	}

	bool color_non_zero( const float color[3] )
	{
		return color && (
			std::fabs( color[0] ) > 1e-6f ||
			std::fabs( color[1] ) > 1e-6f ||
			std::fabs( color[2] ) > 1e-6f
		);
	}

	// Blender's `light.color` is linear Rec.709, and since 2026-09-02
	// Job::Add*Light take a linear triple plus a colour-space name -- so
	// the value passes straight through.  What used to live here was an
	// sRGB OETF encode that existed ONLY to cancel those methods'
	// unconditional gamma DECODE (without it, mid-greys came out ~57 %
	// dim and colours nonlinearly desaturated).  Both the trap and the
	// workaround are gone; see IJob.h's "COLOUR CONVENTION (2026-09-02)".
	//
	// Negative clamp is kept: Blender colour pickers occasionally emit
	// slightly negative tristimulus values, which have no meaning as
	// emitted radiance.
	void blender_light_color( const float linear[3], double out[3] )
	{
		out[0] = std::max( 0.0, double( linear[0] ) );
		out[1] = std::max( 0.0, double( linear[1] ) );
		out[2] = std::max( 0.0, double( linear[2] ) );
	}

	void normalize3( double value[3] )
	{
		const double magnitude = std::sqrt( value[0]*value[0] + value[1]*value[1] + value[2]*value[2] );
		if( magnitude <= 1e-12 ) {
			return;
		}

		value[0] /= magnitude;
		value[1] /= magnitude;
		value[2] /= magnitude;
	}

	const char* uniform_color_space_name( const int color_space )
	{
		switch( color_space )
		{
		case RISE_BLENDER_COLOR_SRGB:
			return "sRGB";
		case RISE_BLENDER_COLOR_ROMM_LINEAR:
		case RISE_BLENDER_COLOR_LINEAR:
		default:
			// Native working-space linear passthrough (RISEPel = Rec709RGBPel).
			// RISE_BLENDER_COLOR_ROMM_LINEAR is a deprecated Stage-A alias whose
			// ABI v4 contract is bit-exact non-colour / normal-map passthrough;
			// routing it to ROMMRGB_Linear post-Stage-B would apply a Bradford +
			// ProPhoto->Rec.709 matrix and warp encoded tangent normals.
			return "Rec709RGB_Linear";
		}
	}

	char texture_color_space_value( const int color_space )
	{
		// Char encoding mirrors Job::AddPNGTexturePainter etc.:
		//   0 = Rec709RGB_Linear  (native working space; preserves bit-exact vector/scalar data)
		//   1 = sRGB
		//   2 = ROMMRGB_Linear    (ProPhoto->Rec.709 matrix; never used by the Blender bridge)
		// Deprecated RISE_BLENDER_COLOR_ROMM_LINEAR maps to 0 to honour its
		// ABI v4 bit-exact normal-map passthrough contract.
		switch( color_space )
		{
		case RISE_BLENDER_COLOR_SRGB:
			return 1;
		case RISE_BLENDER_COLOR_ROMM_LINEAR:
		case RISE_BLENDER_COLOR_LINEAR:
		default:
			return 0;
		}
	}

	unsigned int bounce_limit_from_ui( const uint32_t value )
	{
		return value == 0 ? UINT_MAX : value;
	}

	RISE::GuidingSamplingType guiding_sampling_type_from_int( const uint32_t value )
	{
		return value == 1 ? RISE::eGuidingRIS : RISE::eGuidingOneSampleMIS;
	}

	RISE::OidnQuality oidn_quality_from_int( const uint32_t value )
	{
		switch( value )
		{
		case 1: return RISE::OidnQuality::High;
		case 2: return RISE::OidnQuality::Balanced;
		case 3: return RISE::OidnQuality::Fast;
		case 0:
		default:
			return RISE::OidnQuality::Auto;
		}
	}

	RISE::OidnDevice oidn_device_from_int( const uint32_t value )
	{
		switch( value )
		{
		case 1: return RISE::OidnDevice::CPU;
		case 2: return RISE::OidnDevice::GPU;
		case 0:
		default:
			return RISE::OidnDevice::Auto;
		}
	}

	RISE::OidnPrefilter oidn_prefilter_from_int( const uint32_t value )
	{
		return value == 1 ? RISE::OidnPrefilter::Accurate : RISE::OidnPrefilter::Fast;
	}

	RISE::SMSSeedingMode sms_seeding_mode_from_int( const uint32_t value )
	{
		return value == 1 ? RISE::SMSSeedingMode::Uniform : RISE::SMSSeedingMode::Snell;
	}

	RISE::Matrix4 blender_matrix_to_rise_matrix( const float transform[16] )
	{
		// Blender's mathutils.Matrix iterates by ROWS (per the 4.x
		// API), so the addon's _flatten_matrix produces row-major:
		//   transform[r*4 + c] = m[r][c]
		// Blender uses column-vector math (v' = M·v) with translation
		// at m[0,3], m[1,3], m[2,3].
		//
		// RISE Matrix4 uses _<col><row> naming and the same column-
		// vector convention (Job.cpp matmul confirms this), so the
		// math element at (row R, col C) maps to mx._<col=C, row=R>.
		// In code: mx._<c><r> = transform[r*4 + c].
		//
		// Pre-2026-05 the rotation 3x3 block was transposed (the
		// off-diagonal indices read from the row instead of the
		// column), which made a Blender 90 deg Z rotation render as
		// -90 deg.  Translations were unaffected, which is why
		// axis-aligned default scenes looked correct.
		RISE::Matrix4 matrix;

		matrix._00 = transform[ 0]; matrix._01 = transform[ 4]; matrix._02 = transform[ 8]; matrix._03 = transform[12];
		matrix._10 = transform[ 1]; matrix._11 = transform[ 5]; matrix._12 = transform[ 9]; matrix._13 = transform[13];
		matrix._20 = transform[ 2]; matrix._21 = transform[ 6]; matrix._22 = transform[10]; matrix._23 = transform[14];
		matrix._30 = transform[ 3]; matrix._31 = transform[ 7]; matrix._32 = transform[11]; matrix._33 = transform[15];

		return matrix;
	}

	bool validate_index_array( const uint32_t* indices, const size_t count, const uint32_t limit )
	{
		if( !indices ) {
			return false;
		}

		for( size_t i = 0; i < count; ++i ) {
			if( indices[i] >= limit ) {
				return false;
			}
		}

		return true;
	}

	bool validate_mesh_payload( const rise_blender_mesh& mesh, char* error_message, const size_t error_message_size )
	{
		if( !mesh.name || !mesh.vertices || !mesh.vertex_indices || mesh.num_vertices == 0 || mesh.num_triangles == 0 ) {
			write_error( error_message, error_message_size, "Encountered an invalid mesh payload" );
			return false;
		}

		if( mesh.num_triangles > std::numeric_limits<uint32_t>::max() / 3u ) {
			write_error( error_message, error_message_size, "Mesh triangle count overflows 32-bit corner index range" );
			return false;
		}
		const size_t triangle_index_count = static_cast<size_t>( mesh.num_triangles ) * 3;

		if( !validate_index_array( mesh.vertex_indices, triangle_index_count, mesh.num_vertices ) ) {
			write_error( error_message, error_message_size, "Mesh vertex indices are out of range" );
			return false;
		}

		if( mesh.num_normals > 0 && !mesh.use_face_normals ) {
			if( !mesh.normals || !validate_index_array( mesh.normal_indices, triangle_index_count, mesh.num_normals ) ) {
				write_error( error_message, error_message_size, "Mesh normal payload is invalid" );
				return false;
			}
		}

		if( mesh.num_uvs > 0 ) {
			if( !mesh.uvs || !validate_index_array( mesh.uv_indices, triangle_index_count, mesh.num_uvs ) ) {
				write_error( error_message, error_message_size, "Mesh UV payload is invalid" );
				return false;
			}
		}

		if( mesh.num_named_attributes > 0 ) {
			if( !mesh.named_attributes ) {
				write_error( error_message, error_message_size, "Mesh named_attributes array is null" );
				return false;
			}
			for( uint32_t i = 0; i < mesh.num_named_attributes; ++i ) {
				const rise_blender_mesh_attribute& attr = mesh.named_attributes[i];
				if( !attr.name || !attr.name[0] || !attr.rgba ||
					static_cast<size_t>( attr.num_corners ) != triangle_index_count )
				{
					write_error( error_message, error_message_size, "Mesh named corner attribute payload is invalid" );
					return false;
				}
				for( uint32_t j = 0; j < i; ++j ) {
					if( std::strcmp( mesh.named_attributes[j].name, attr.name ) == 0 ) {
						write_error( error_message, error_message_size, "Mesh named_attributes contains duplicate attribute names" );
						return false;
					}
				}
			}
		}

		return true;
	}

	struct RGBAStorageLayout
	{
		size_t row_values;
		size_t values;
		size_t bytes;
	};

	template<typename Scalar>
	RGBAStorageLayout checked_rgba_storage( const uint32_t width, const uint32_t height )
	{
		// The ABI carries dimensions, not a 32-bit channel count. Check the
		// actual native storage/container limits before multiplying.
		const size_t maximum = std::numeric_limits<size_t>::max();
		const size_t native_width = width;
		if( native_width == 0 || height == 0 || native_width > maximum / 4u )
			throw std::length_error( "Blender RGBA row size is not representable" );
		const size_t row_values = native_width * 4u;
		const size_t maximum_values = std::min( maximum / sizeof(Scalar), std::vector<Scalar>().max_size() );
		if( height > maximum_values / row_values )
			throw std::length_error( "Blender RGBA image size is not representable" );
		const size_t values = row_values * height;
		return { row_values, values, values * sizeof(Scalar) };
	}

	size_t rgba_value_offset( const size_t y, const size_t x, const size_t width )
	{
		// Callers first validate the full image layout and rectangle bounds.
		return (y * width + x) * 4u;
	}

	bool valid_image_region( const unsigned int width, const unsigned int height,
		const unsigned int top, const unsigned int left,
		const unsigned int bottom, const unsigned int right )
	{
		return width != 0 && height != 0 && top <= bottom && left <= right &&
			bottom < height && right < width;
	}

	class MemoryRasterizerOutput : public RISE::IJobRasterizerOutput
	{
	protected:
		std::vector<float> rgba_;
		unsigned int width_;
		unsigned int height_;
		rise_blender_image_callback image_callback_;
		void* user_data_;
		mutable std::mutex buffer_mutex_;

	public:
		MemoryRasterizerOutput( rise_blender_image_callback image_callback, void* user_data ) :
			width_( 0 ),
			height_( 0 ),
			image_callback_( image_callback ),
			user_data_( user_data )
		{
		}

		bool PremultipliedAlpha() override
		{
			// Blender's Combined render pass expects associated (premultiplied)
			// linear RGBA.  For opaque pixels (a == 1) this is bit-identical to
			// straight RGB; for transparent-film edges (0 < a < 1) it matches
			// Cycles' premultiplied silhouette coverage without dark fringing.
			return true;
		}

		int GetColorSpace() override
		{
			return 0;
		}

		void OutputImageRGBA16(
			const unsigned short* pImageData,
			const unsigned int width,
			const unsigned int height,
			const unsigned int rc_top,
			const unsigned int rc_left,
			const unsigned int rc_bottom,
			const unsigned int rc_right
		) override
		{
			// Legacy 16-bit path.  RISE now drives the HDR float path
			// via `WantsFloat32` + `OutputImageRGBA32F` below, so this
			// callback shouldn't fire in production renders — kept for
			// the pure-virtual contract and as a safety fallback for
			// any RISE build that predates the float32 plumbing.
			if( !pImageData || !valid_image_region( width, height, rc_top, rc_left, rc_bottom, rc_right ) ) {
				return;
			}
			const auto storage = checked_rgba_storage<float>( width, height );

			{
				std::lock_guard<std::mutex> guard( buffer_mutex_ );

				if( width_ != width || height_ != height || rgba_.empty() ) {
					rgba_.assign( storage.values, 0.0f );
					width_ = width;
					height_ = height;
				}

				for( unsigned int y = rc_top; y <= rc_bottom; ++y ) {
					for( unsigned int x = rc_left; x <= rc_right; ++x ) {
						const size_t offset = rgba_value_offset( y, x, width_ );
						rgba_[offset+0] = float( pImageData[offset+0] ) / 65535.0f;
						rgba_[offset+1] = float( pImageData[offset+1] ) / 65535.0f;
						rgba_[offset+2] = float( pImageData[offset+2] ) / 65535.0f;
						rgba_[offset+3] = float( pImageData[offset+3] ) / 65535.0f;
					}
				}
			}

			if( image_callback_ ) {
				const unsigned int region_width = rc_right - rc_left + 1;
				const unsigned int region_height = rc_bottom - rc_top + 1;
				const auto region_storage = checked_rgba_storage<unsigned short>( region_width, region_height );
				std::vector<unsigned short> region_rgba( region_storage.values, 0 );

				for( unsigned int y = 0; y < region_height; ++y ) {
					const unsigned short* src = pImageData + rgba_value_offset( static_cast<size_t>(rc_top) + y, rc_left, width );
					unsigned short* dst = region_rgba.data() + static_cast<size_t>(y) * region_storage.row_values;
					std::memcpy( dst, src, sizeof( unsigned short ) * region_storage.row_values );
				}

				image_callback_(
					user_data_,
					region_rgba.data(),
					region_width,
					region_height,
					width,
					height,
					rc_top,
					rc_left
				);
			}
		}

		bool WantsFloat32() override
		{
			// HDR path: Blender's render pass consumes linear-float
			// RGBA and applies its own view transform (Filmic) +
			// exposure compensation downstream.  Without this opt-in
			// the 16-bit Integerize step clamps every linear value
			// > 1.0 to 1.0, leaving no HDR headroom for Filmic.
			// Verified against the Cycles reference: pre-fix RISE
			// peaked at linear value 1.10; Cycles delivers up to ~223
			// for sun-disc pixels on the same scene.
			return true;
		}

		void OutputImageRGBA32F(
			const float* pImageData,
			const unsigned int width,
			const unsigned int height,
			const unsigned int rc_top,
			const unsigned int rc_left,
			const unsigned int rc_bottom,
			const unsigned int rc_right
		) override
		{
			if( !pImageData || !valid_image_region( width, height, rc_top, rc_left, rc_bottom, rc_right ) ) {
				return;
			}
			const auto storage = checked_rgba_storage<float>( width, height );

			{
				std::lock_guard<std::mutex> guard( buffer_mutex_ );

				if( width_ != width || height_ != height || rgba_.empty() ) {
					rgba_.assign( storage.values, 0.0f );
					width_ = width;
					height_ = height;
				}

				for( unsigned int y = rc_top; y <= rc_bottom; ++y ) {
					for( unsigned int x = rc_left; x <= rc_right; ++x ) {
						const size_t offset = rgba_value_offset( y, x, width_ );
						rgba_[offset+0] = pImageData[offset+0];
						rgba_[offset+1] = pImageData[offset+1];
						rgba_[offset+2] = pImageData[offset+2];
						rgba_[offset+3] = pImageData[offset+3];
					}
				}
			}

			// Preview callback still ships uint16 (the addon's preview
			// loop unpacks 16-bit via `array.array("H")`).  Quantize
			// here, clamping HDR > 1.0 to display-max — this is just
			// the preview, not the final image; HDR is preserved in
			// `rgba_` for the final `_set_pass_rect` delivery.
			if( image_callback_ ) {
				const unsigned int region_width = rc_right - rc_left + 1;
				const unsigned int region_height = rc_bottom - rc_top + 1;
				const auto region_storage = checked_rgba_storage<unsigned short>( region_width, region_height );
				std::vector<unsigned short> region_rgba( region_storage.values, 0 );

				for( unsigned int y = 0; y < region_height; ++y ) {
					for( unsigned int x = 0; x < region_width; ++x ) {
						const size_t src = rgba_value_offset( static_cast<size_t>(rc_top) + y,
							static_cast<size_t>(rc_left) + x, width );
						const size_t dst = rgba_value_offset( y, x, region_width );
						for( int c = 0; c < 4; ++c ) {
							float v = pImageData[src + c];
							// Keep non-finite values out of float-to-integer casts.
							// Final float pixels above remain untouched.
							if( !(v > 0.0f) ) v = 0.0f;
							else if( v >= 1.0f ) v = 1.0f;
							region_rgba[dst + c] = static_cast<unsigned short>( v * 65535.0f + 0.5f );
						}
					}
				}

				image_callback_(
					user_data_,
					region_rgba.data(),
					region_width,
					region_height,
					width,
					height,
					rc_top,
					rc_left
				);
			}
		}

		bool CopyToResult( rise_blender_render_result& result ) const
		{
			std::lock_guard<std::mutex> guard( buffer_mutex_ );

			if( rgba_.empty() || width_ == 0 || height_ == 0 ) {
				return false;
			}

			const auto storage = checked_rgba_storage<float>( width_, height_ );
			if( rgba_.size() != storage.values ) return false;
			result.rgba = static_cast<float*>( std::malloc( storage.bytes ) );
			if( !result.rgba ) {
				return false;
			}

			std::memcpy( result.rgba, rgba_.data(), storage.bytes );
			result.width = width_;
			result.height = height_;
			return true;
		}
	};

	// ASCII-only character classes.  <cctype>'s are locale-dependent: under
	// the UTF-8 LC_CTYPE Blender's Python sets on macOS they classify bytes
	// 0x80-0xFF as Latin-1, which would keep half of a UTF-8 sequence and
	// rewrite the other half.
	inline bool ascii_space( const unsigned char c ) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v'; }
	inline bool ascii_alnum( const unsigned char c ) { return ( c >= '0' && c <= '9' ) || ( c >= 'a' && c <= 'z' ) || ( c >= 'A' && c <= 'Z' ); }
	inline char ascii_lower( const char c ) { return ( c >= 'A' && c <= 'Z' ) ? static_cast<char>( c - 'A' + 'a' ) : c; }

	std::string normalize_progress_title( const char* raw )
	{
		if( !raw ) {
			return std::string();
		}
		std::string s( raw );
		size_t start = 0;
		while( start < s.size() && ascii_space( static_cast<unsigned char>( s[start] ) ) ) {
			++start;
		}
		size_t end = s.size();
		while( end > start ) {
			const unsigned char ch = static_cast<unsigned char>( s[end - 1] );
			if( ascii_space( ch ) || ch == ':' ) {
				--end;
			} else {
				break;
			}
		}
		return s.substr( start, end - start );
	}

	class ProgressBridge : public RISE::IProgressCallback
	{
	protected:
		rise_blender_progress_callback callback_;
		rise_blender_progress_info_callback info_callback_;
		void* user_data_;
		std::mutex mutex_;
		RISE::RenderETAEstimator eta_;
		std::string current_title_;
		double last_poll_elapsed_;
		std::atomic<bool> aborted_;

	public:
		ProgressBridge(
			rise_blender_progress_callback callback,
			rise_blender_progress_info_callback info_callback,
			void* user_data
		) :
			callback_( callback ),
			info_callback_( info_callback ),
			user_data_( user_data ),
			last_poll_elapsed_( 0.0 ),
			aborted_( false )
		{
			eta_.Begin();
		}

		bool Progress( const double progress, const double total ) override
		{
			if( aborted_.load( std::memory_order_relaxed ) ) {
				return false;
			}
			if( !callback_ && !info_callback_ ) {
				return true;
			}
			if( !std::isfinite( progress ) || !std::isfinite( total ) || total <= 0.0 ) {
				return !aborted_.load( std::memory_order_relaxed );
			}

			std::lock_guard<std::mutex> lock( mutex_ );
			if( aborted_.load( std::memory_order_relaxed ) ) {
				return false;
			}

			eta_.Update( progress, total );
			const float frac = clamp_value<float>( static_cast<float>( eta_.ProgressFraction() ), 0.0f, 1.0f );
			const double elapsed = eta_.ElapsedSeconds();
			double remaining = -1.0;
			const bool has_remaining = eta_.RemainingSeconds( remaining );

			bool keep_going = true;
			if( callback_ ) {
				keep_going = ( callback_( user_data_, frac, 0 ) != 0 ) && keep_going;
			}
			if( info_callback_ ) {
				rise_blender_progress_info info;
				info.progress = frac;
				info.elapsed_seconds = elapsed;
				info.remaining_seconds = has_remaining ? remaining : -1.0;
				info.has_remaining = has_remaining ? 1 : 0;
				info.title = current_title_.c_str();
				keep_going = ( info_callback_( user_data_, &info ) != 0 ) && keep_going;
			}
			if( !keep_going ) {
				aborted_.store( true, std::memory_order_relaxed );
			}
			return keep_going;
		}

		void SetTitle( const char* title ) override
		{
			if( aborted_.load( std::memory_order_relaxed ) ) {
				return;
			}
			const std::string normalized = normalize_progress_title( title );
			if( normalized.empty() ) {
				return;
			}

			std::lock_guard<std::mutex> lock( mutex_ );
			if( aborted_.load( std::memory_order_relaxed ) ) {
				return;
			}
			// Progressive passes re-emit the same phase title ("Rasterizing Scene: ")
			// at the start of every pass while progress continues monotonically
			// across all passes.  Keep ETA continuity when the title is unchanged.
			if( normalized == current_title_ ) {
				return;
			}

			current_title_ = normalized;
			eta_.Begin();
			last_poll_elapsed_ = 0.0;

			if( !callback_ && !info_callback_ ) {
				return;
			}

			bool keep_going = true;
			if( callback_ ) {
				keep_going = ( callback_( user_data_, -1.0f, current_title_.c_str() ) != 0 ) && keep_going;
			}
			if( info_callback_ ) {
				rise_blender_progress_info info;
				info.progress = -1.0f;
				info.elapsed_seconds = 0.0;
				info.remaining_seconds = -1.0;
				info.has_remaining = 0;
				info.title = current_title_.c_str();
				keep_going = ( info_callback_( user_data_, &info ) != 0 ) && keep_going;
			}
			if( !keep_going ) {
				aborted_.store( true, std::memory_order_relaxed );
			}
		}

		// Throttled cancellation check during indeterminate setup phases
		// (mesh/object upload before rasterization begins).
		bool PollStageCancel()
		{
			if( aborted_.load( std::memory_order_relaxed ) ) {
				return true;
			}
			if( !callback_ && !info_callback_ ) {
				return false;
			}

			std::lock_guard<std::mutex> lock( mutex_ );
			if( aborted_.load( std::memory_order_relaxed ) ) {
				return true;
			}
			const double elapsed = eta_.ElapsedSeconds();
			if( ( elapsed - last_poll_elapsed_ ) < 0.1 ) {
				return false;
			}
			last_poll_elapsed_ = elapsed;

			bool keep_going = true;
			if( callback_ ) {
				keep_going = ( callback_( user_data_, -1.0f, current_title_.c_str() ) != 0 ) && keep_going;
			}
			if( info_callback_ ) {
				rise_blender_progress_info info;
				info.progress = -1.0f;
				info.elapsed_seconds = elapsed;
				info.remaining_seconds = -1.0;
				info.has_remaining = 0;
				info.title = current_title_.c_str();
				keep_going = ( info_callback_( user_data_, &info ) != 0 ) && keep_going;
			}
			if( !keep_going ) {
				aborted_.store( true, std::memory_order_relaxed );
			}
			return !keep_going;
		}

		bool IsCancelled() const override
		{
			return aborted_.load( std::memory_order_relaxed );
		}

		bool Aborted() const
		{
			return aborted_.load( std::memory_order_relaxed );
		}
	};

#ifdef RISE_BLENDER_ENABLE_OPENVDB
	//! `text` with every '%' doubled, so it is literal inside a printf format.
	std::string escape_printf_percent( const std::string& text )
	{
		std::string out;
		out.reserve( text.size() );
		for( const char c : text ) {
			out.push_back( c );
			if( c == '%' ) {
				out.push_back( '%' );
			}
		}
		return out;
	}
#endif

	struct SliceStackInfo
	{
		std::filesystem::path directory;
		std::string file_pattern;
		unsigned int width;
		unsigned int height;
		unsigned int start_z;
		unsigned int end_z;
		double density_scale;
	};

	struct VolumeCacheGuard
	{
		std::vector<std::filesystem::path> directories;

		~VolumeCacheGuard()
		{
			for( std::vector<std::filesystem::path>::const_reverse_iterator it = directories.rbegin(); it != directories.rend(); ++it ) {
				std::error_code ec;
				std::filesystem::remove_all( *it, ec );
			}
		}
	};

#ifdef RISE_BLENDER_ENABLE_OPENVDB
	bool openvdb_initialized()
	{
		static bool initialized = false;
		if( !initialized ) {
			openvdb::initialize();
			initialized = true;
		}
		return initialized;
	}

	bool make_volume_cache_directory(
		const char* temp_root,
		std::filesystem::path& directory,
		char* error_message,
		const size_t error_message_size
	)
	{
		std::filesystem::path root = ( temp_root && temp_root[0] ) ? std::filesystem::path( temp_root ) : std::filesystem::temp_directory_path();
		std::error_code ec;
		std::filesystem::create_directories( root, ec );
		if( ec ) {
			write_error( error_message, error_message_size, "Failed to create the temporary directory for VDB conversion" );
			return false;
		}

		for( int attempt = 0; attempt < 64; ++attempt ) {
			char suffix[64] = {0};
			std::snprintf( suffix, sizeof( suffix ), "rise_blender_vdb_%d_%d", int( std::time( 0 ) & 0x7fffffff ), attempt );
			std::filesystem::path candidate = root / suffix;
			if( std::filesystem::create_directory( candidate, ec ) ) {
				directory = candidate;
				return true;
			}
			ec.clear();
		}

		write_error( error_message, error_message_size, "Failed to allocate a unique temporary directory for VDB conversion" );
		return false;
	}

	template<typename GridT>
	bool create_slice_stack_from_grid(
		typename GridT::Ptr grid,
		const char* temp_root,
		SliceStackInfo& stack_info,
		char* error_message,
		const size_t error_message_size
	)
	{
		const openvdb::CoordBBox bbox = grid->evalActiveVoxelBoundingBox();
		if( bbox.empty() ) {
			write_error( error_message, error_message_size, "The VDB density grid is empty" );
			return false;
		}

		const openvdb::Coord dim = bbox.dim();
		if( dim.x() <= 0 || dim.y() <= 0 || dim.z() <= 0 ) {
			write_error( error_message, error_message_size, "The VDB density grid has invalid dimensions" );
			return false;
		}

		stack_info.width = static_cast<unsigned int>( dim.x() );
		stack_info.height = static_cast<unsigned int>( dim.y() );
		stack_info.start_z = 0;
		stack_info.end_z = static_cast<unsigned int>( dim.z() - 1 );
		stack_info.density_scale = 0.0;

		for( typename GridT::ValueOnCIter iter = grid->cbeginValueOn(); iter; ++iter ) {
			const double value = static_cast<double>( *iter );
			if( std::isfinite( value ) && value > stack_info.density_scale ) {
				stack_info.density_scale = value;
			}
		}

		if( !make_volume_cache_directory( temp_root, stack_info.directory, error_message, error_message_size ) ) {
			return false;
		}

		// The pattern is a printf format (the slice writer here and RISE's
		// heterogeneous-medium reader both expand it), so a '%' in the
		// directory -- a temp folder like "50% off" -- must be escaped.
		stack_info.file_pattern = escape_printf_percent( stack_info.directory.string() ) + "/slice_%04d.raw";

		typename GridT::ConstAccessor accessor = grid->getConstAccessor();
		const int min_x = bbox.min().x();
		const int min_y = bbox.min().y();
		const int min_z = bbox.min().z();

		for( unsigned int z = stack_info.start_z; z <= stack_info.end_z; ++z ) {
			std::vector<unsigned char> slice( stack_info.width * stack_info.height, 0 );
			for( unsigned int y = 0; y < stack_info.height; ++y ) {
				for( unsigned int x = 0; x < stack_info.width; ++x ) {
					const openvdb::Coord coord( min_x + int( x ), min_y + int( y ), min_z + int( z ) );
					double value = static_cast<double>( accessor.getValue( coord ) );
					if( !std::isfinite( value ) || value < 0.0 ) {
						value = 0.0;
					}

					double normalized = 0.0;
					if( stack_info.density_scale > 0.0 ) {
						normalized = clamp_value<double>( value / stack_info.density_scale, 0.0, 1.0 );
					}
					slice[y * stack_info.width + x] = static_cast<unsigned char>( std::lround( normalized * 255.0 ) );
				}
			}

			char filename[4096] = {0};
			std::snprintf( filename, sizeof( filename ), stack_info.file_pattern.c_str(), z );
			std::ofstream stream( filename, std::ios::binary );
			if( !stream ) {
				write_error( error_message, error_message_size, "Failed to write a temporary density slice for VDB conversion" );
				return false;
			}
			stream.write( reinterpret_cast<const char*>( &slice[0] ), std::streamsize( slice.size() ) );
			if( !stream.good() ) {
				write_error( error_message, error_message_size, "Failed while writing a temporary density slice for VDB conversion" );
				return false;
			}
		}

		return true;
	}

	bool create_vdb_slice_stack(
		const char* source_filepath,
		const char* grid_name,
		const char* temp_root,
		SliceStackInfo& stack_info,
		char* error_message,
		const size_t error_message_size
	)
	{
		openvdb_initialized();

		if( !source_filepath || !source_filepath[0] ) {
			write_error( error_message, error_message_size, "A heterogeneous volume payload is missing its VDB file path" );
			return false;
		}

		if( !grid_name || !grid_name[0] ) {
			write_error( error_message, error_message_size, "A heterogeneous volume payload is missing its density grid name" );
			return false;
		}

		try {
			openvdb::io::File file( source_filepath );
			file.open();
			openvdb::GridBase::Ptr base_grid = file.readGrid( grid_name );
			file.close();

			if( !base_grid ) {
				write_error( error_message, error_message_size, "Failed to read the requested VDB density grid" );
				return false;
			}

			if( openvdb::FloatGrid::Ptr float_grid = openvdb::gridPtrCast<openvdb::FloatGrid>( base_grid ) ) {
				return create_slice_stack_from_grid<openvdb::FloatGrid>( float_grid, temp_root, stack_info, error_message, error_message_size );
			}
			if( openvdb::DoubleGrid::Ptr double_grid = openvdb::gridPtrCast<openvdb::DoubleGrid>( base_grid ) ) {
				return create_slice_stack_from_grid<openvdb::DoubleGrid>( double_grid, temp_root, stack_info, error_message, error_message_size );
			}
		} catch( const std::exception& exc ) {
			write_error( error_message, error_message_size, exc.what() );
			return false;
		}

		write_error( error_message, error_message_size, "RISE only supports float or double VDB density grids for heterogeneous media" );
		return false;
	}
#endif

	//////////////////////////////////////////////////////////////////////
	// ABI v28 `.RISEscene` export.
	//
	// The export does NOT have its own translation.  `rise_blender_export_scene`
	// runs the very build a render runs (build_render_job below) with a
	// SceneTextRecorder installed, and every translation step that registers
	// something in the job also appends the scene-language chunk that
	// registers the same thing.  Each chunk is committed only after the job
	// call it mirrors succeeded, so the file lists what the job holds --
	// minus what the export reports as a warning (an object hidden from rays,
	// a render-only setting such as transparent film or a region) -- in the
	// order the job got it (references always point backwards).
	//
	// Scene-language constraints the recorder enforces (src/Library/Cst lexer):
	// a value is every token to the end of its line and a token stops at
	// whitespace, `#`, `{`, `}` and `/*`.  Entity names therefore go through
	// one sanitising map (every reference is rewritten through the same map,
	// so renames are consistent), and a value that would need one of those
	// characters fails the export with a message instead of writing a file
	// that parses differently.  External files are copied into
	// `<stem>_assets/` beside the scene and referenced by absolute path
	// (a relative path in a scene resolves against the working directory,
	// then RISE_MEDIA_PATH -- MediaPathLocator::Find -- never the scene's
	// own folder).
	//////////////////////////////////////////////////////////////////////

	class SceneTextRecorder
	{
	public:
		//! Assets are written to a per-process staging folder.  Commit()
		//! publishes the scene file and the assets together (a short sequence
		//! of renames, not one atomic step): the scene goes
		//! to a partial file first, the previous assets folder is moved aside,
		//! the staging folder and then the scene are renamed into place, and
		//! only then is the previous folder deleted.  A failure rolls back;
		//! if the rollback itself cannot put the previous folder back (a file
		//! locked by another program), the error says where it now is and
		//! nothing deletes it.  An export with no assets of its own still
		//! moves the previous folder away, so the published folder only ever
		//! holds this export's files.  The assets folder carries a marker file
		//! naming the scene file it belongs to; a same-named folder WITHOUT it
		//! (the user's own `scene_assets/`), or one that belongs to another
		//! scene file with the same stem (`shot.RISEscene` vs `shot.rise`), is
		//! never replaced (CheckDestination).
		//! The scene text always references the FINAL folder.
		SceneTextRecorder( const std::filesystem::path& scene_path )
			: scene_path_( scene_path )
		{
			stem_ = ExportStem( scene_path.stem().u8string() );
			const std::string pid = std::to_string( ProcessId() );
			assets_dir_ = scene_path.parent_path() / ( stem_ + "_assets" );
			stage_dir_ = scene_path.parent_path() / ( stem_ + "_assets.partial-" + pid );
			old_dir_ = scene_path.parent_path() / ( stem_ + "_assets.old-" + pid );
			// A staging folder left by an earlier export of a process with
			// this id carries the staging marker (or, if it died inside
			// Commit, the assets marker) and is ours to clear; any other
			// folder at that path is not, and is never touched.
			std::error_code ec;
			if( std::filesystem::exists( stage_dir_, ec ) ) {
				if( std::filesystem::exists( stage_dir_ / StagingMarker(), ec ) ||
					std::filesystem::exists( stage_dir_ / AssetsMarker(), ec ) ) {
					std::filesystem::remove_all( stage_dir_, ec );
				} else {
					Fail( "export: '" + stage_dir_.u8string() + "' already exists and was not made by a RISE export; "
						"move that folder or export under another name" );
				}
			}
		}

		~SceneTextRecorder()
		{
			if( owns_stage_ ) {
				std::error_code ec;
				std::filesystem::remove_all( stage_dir_, ec );	// no-op after a successful Commit()
			}
		}

		//! The marker a RISE export writes into its staging folder.
		static const char* StagingMarker() { return ".rise_blender_staging"; }

		//! The marker a RISE export writes into its assets folder.
		static const char* AssetsMarker() { return ".rise_blender_export"; }

		//! The file-name stem every exported file uses: the scene stem
		//! sanitised, plus a hash of the raw stem when sanitising changed it,
		//! so "my scene" and "my_scene" (or two non-ASCII names) practically
		//! never share an assets folder or an output image (the low 32 bits
		//! of a 64-bit FNV-1a hash; a collision is also caught by the
		//! folder's owner marker).
		static std::string ExportStem( const std::string& raw )
		{
			const std::string clean = SanitizeFileStem( raw );
			if( clean == raw ) {
				return clean;
			}
			unsigned long long h = 1469598103934665603ull;	// FNV-1a
			for( const unsigned char c : raw ) {
				h = ( h ^ c ) * 1099511628211ull;
			}
			char suffix[24];
			std::snprintf( suffix, sizeof( suffix ), "-%08llx", h & 0xffffffffull );
			return clean + suffix;
		}

		const std::string& stem() const { return stem_; }

		//! Refuse to replace a folder at the assets path that a RISE export
		//! did not write.
		bool CheckDestination()
		{
			std::error_code ec;
			if( !std::filesystem::exists( assets_dir_, ec ) ) {
				return true;
			}
			if( !std::filesystem::is_directory( assets_dir_, ec ) ||
				!std::filesystem::exists( assets_dir_ / AssetsMarker(), ec ) )
			{
				Fail( "export: '" + assets_dir_.u8string() + "' already exists and was not written by a RISE export; "
					"export under another name or move that folder" );
				return false;
			}
			std::ifstream marker( assets_dir_ / AssetsMarker() );
			std::string line;
			std::getline( marker, line );
			if( !line.empty() && line.back() == '\r' ) {
				line.pop_back();	// written on Windows, read elsewhere
			}
			const std::string owner = MarkerLine();
			// Every RISE export writes the owner line, so an empty or unreadable
			// one is not proof of ownership: refuse rather than replace.
			if( line != owner && !SameFileDifferentCase( line ) ) {
				Fail( "export: '" + assets_dir_.u8string() + "' belongs to another export (" + line +
					"); export under another name" );
				return false;
			}
			return true;
		}

		//! A marker naming this scene file in a different letter case: the
		//! same file only where the filesystem folds case ("shot.RISEscene"
		//! is "shot.risescene" on default APFS / NTFS).  On a case-sensitive
		//! one they are two scene files sharing the stem's folder (the stem,
		//! and so `shot_assets/`, is the same), and the other's assets must
		//! not be replaced.
		bool SameFileDifferentCase( const std::string& markerLine ) const
		{
			const std::string prefix = "Written by the RISE Blender export for ";
			if( markerLine.compare( 0, prefix.size(), prefix ) != 0 ) {
				return false;
			}
			const std::string other = markerLine.substr( prefix.size() );
			const std::string mine = scene_path_.filename().u8string();
			if( Fold( other ) != Fold( mine ) ) {
				return false;
			}
			std::error_code ec;
			const std::filesystem::path otherPath = scene_path_.parent_path() / std::filesystem::u8path( other );
			const std::filesystem::path minePath = scene_path_.parent_path() / std::filesystem::u8path( mine );
			if( !std::filesystem::exists( otherPath, ec ) ) {
				// The other scene file is gone from here (deleted, or moved --
				// a moved one still names this folder by absolute path, and
				// loses its assets, as any re-export of its stem would).
				return true;
			}
			return std::filesystem::exists( minePath, ec ) && std::filesystem::equivalent( otherPath, minePath, ec ) && !ec;
		}

		//! The marker's first line: names the scene file the folder belongs to.
		std::string MarkerLine() const
		{
			return "Written by the RISE Blender export for " + scene_path_.filename().u8string();
		}

		//! Write `text` as the scene file and publish the assets with it.
		bool Commit( const std::string& text )
		{
			// Again: the build (minutes, for a large scene) ran since the
			// export's first check, and a folder another program or export
			// made in that time is not ours to replace.
			if( !CheckDestination() ) {
				return false;
			}
			std::error_code ec;
			const std::filesystem::path partial = scene_path_.parent_path() /
				( scene_path_.filename().u8string() + ".partial-" + std::to_string( ProcessId() ) );
			{
				std::ofstream file( partial, std::ios::binary | std::ios::trunc );
				file.write( text.data(), static_cast<std::streamsize>( text.size() ) );
				file.close();
				if( !file ) {
					std::filesystem::remove( partial, ec );
					Fail( "export: cannot write '" + partial.u8string() + "'" );
					return false;
				}
			}
			// The previous export's assets go aside whether or not this export
			// has any (CheckDestination proved the folder is a RISE export's),
			// so the published folder only ever holds this export's assets.
			const bool haveAssets = owns_stage_ && std::filesystem::exists( stage_dir_, ec );
			bool movedOld = false;
			if( haveAssets ) {
				std::filesystem::remove( stage_dir_ / StagingMarker(), ec );
				std::ofstream marker( stage_dir_ / AssetsMarker(), std::ios::trunc );
				marker << MarkerLine() << "\n";
				marker.close();
				if( !marker ) {
					// A published folder without its marker would block every
					// later export to this path.
					std::filesystem::remove( partial, ec );
					Fail( "export: cannot write the assets folder's marker in '" + stage_dir_.u8string() + "'" );
					return false;
				}
			}
			// A leftover from an earlier failed rollback may hold the only copy
			// of a previous export's assets: never delete it, pick a free name.
			for( int n = 1; std::filesystem::exists( old_dir_, ec ); ++n ) {
				old_dir_ = scene_path_.parent_path() /
					( stem_ + "_assets.old-" + std::to_string( ProcessId() ) + "-" + std::to_string( n ) );
			}
			if( std::filesystem::exists( assets_dir_, ec ) ) {
				ec.clear();
				std::filesystem::rename( assets_dir_, old_dir_, ec );
				if( ec ) {
					std::filesystem::remove( partial, ec );
					Fail( "export: cannot move the previous assets aside: " + ec.message() );
					return false;
				}
				movedOld = true;
			}
			if( haveAssets ) {
				ec.clear();
				std::filesystem::rename( stage_dir_, assets_dir_, ec );
				if( ec ) {
					const std::string why = ec.message();
					std::filesystem::remove( partial, ec );
					Fail( "export: cannot move the assets into place: " + why + RestoreOld( movedOld ) );
					return false;
				}
			}
			ec.clear();
			std::filesystem::rename( partial, scene_path_, ec );
			if( ec ) {
				const std::string why = ec.message();
				if( haveAssets ) {
					std::filesystem::remove_all( assets_dir_, ec );
				}
				std::filesystem::remove( partial, ec );
				Fail( "export: cannot write '" + scene_path_.u8string() + "': " + why + RestoreOld( movedOld ) );
				return false;
			}
			if( movedOld ) {
				ec.clear();
				std::filesystem::remove_all( old_dir_, ec );
				if( ec ) {
					// The export stands; only the previous export's copy is left.
					Warn( "The previous export's assets could not be deleted (" + ec.message() + "); they remain in '" +
						old_dir_.u8string() + "'." );
				}
			}
			return true;
		}

		//! Rollback: put the previous assets folder back.  Returns text for
		//! the error message when it cannot (the folder is then left where it
		//! is, never deleted).
		std::string RestoreOld( const bool movedOld )
		{
			if( !movedOld ) {
				return std::string();
			}
			std::error_code ec;
			std::filesystem::rename( old_dir_, assets_dir_, ec );
			if( ec ) {
				return "; the previous export's assets could not be put back (" + ec.message() + ") and are in '" +
					old_dir_.u8string() + "'";
			}
			return std::string();
		}

		static unsigned long ProcessId()
		{
#ifdef _WIN32
			return static_cast<unsigned long>( _getpid() );
#else
			return static_cast<unsigned long>( getpid() );
#endif
		}

		bool ok() const { return error_.empty(); }
		const std::string& error() const { return error_; }
		const std::vector<std::string>& warnings() const { return warnings_; }
		const std::filesystem::path& assets_dir() const { return assets_dir_; }

		void Fail( const std::string& message ) {
			if( error_.empty() ) {
				error_ = message;
			}
		}

		void Warn( const std::string& message ) {
			for( const std::string& w : warnings_ ) {
				if( w == message ) {
					return;
				}
			}
			warnings_.push_back( message );
		}

		//! Record a finished chunk under `key` (category + bridge name, e.g.
		//! "material/Glass").  A later Amend() of the same key finds it.
		void Append( const std::string& key, const std::string& text )
		{
			entries_.push_back( Entry{ key, text } );
		}

		//! Record a chunk just before the last one recorded under `before`
		//! (appended when there is none) -- for a dependency recorded only
		//! once its dependent has succeeded.
		void InsertBefore( const std::string& before, const std::string& key, const std::string& text )
		{
			for( size_t i = entries_.size(); i-- > 0; ) {
				if( entries_[i].key == before ) {
					entries_.insert( entries_.begin() + static_cast<std::ptrdiff_t>( i ), Entry{ key, text } );
					return;
				}
			}
			entries_.push_back( Entry{ key, text } );
		}

		//! Add param lines to an already-recorded chunk and move it to the
		//! end, after anything recorded since (so a param may reference an
		//! entity registered after the chunk itself -- material alpha binds a
		//! coverage painter the bridge registers after the material).
		bool Amend( const std::string& key, const std::string& lines )
		{
			for( size_t i = entries_.size(); i-- > 0; ) {
				if( entries_[i].key != key ) {
					continue;
				}
				Entry entry = entries_[i];
				const size_t close = entry.text.rfind( "}\n" );
				if( close == std::string::npos ) {
					return false;
				}
				entry.text.insert( close, lines );
				entries_.erase( entries_.begin() + static_cast<std::ptrdiff_t>( i ) );
				entries_.push_back( entry );
				return true;
			}
			return false;
		}

		//! The sanitised scene-language name for a bridge entity name.  Stable
		//! (the same input always maps to the same output) and injective
		//! (two different inputs never share an output).
		//! `category` (a ChunkCategory, or -1) is the kind of entity being
		//! named, so a Ref() can tell whether a slot could resolve it.
		std::string Name( const char* raw, const int category = -1 )
		{
			const std::string key = raw ? raw : "";
			if( category >= 0 ) {
				categories_[key].insert( category );	// one name can be a material AND a painter
			}
			const auto found = names_.find( key );
			if( found != names_.end() ) {
				return found->second;
			}
			std::string clean;
			clean.reserve( key.size() );
			for( const char c : key ) {
				const unsigned char u = static_cast<unsigned char>( c );
				clean.push_back( ( ascii_alnum( u ) || c == '_' || c == '.' || c == ':' || c == '-' || c == '+' ) ? c : '_' );
			}
			// A name must never read as a numeric literal or as "none", which
			// Reference params treat specially.
			double ignored = 0.0;
			if( clean.empty() || clean == "none" || ParseNumber( clean, ignored ) ) {
				clean = "n_" + clean;
			}
			// A name that needed no change keeps itself whenever it can; one
			// that was rewritten gets a `__rs` marker, so it cannot later
			// take a valid name another entity already uses verbatim.
			const bool changed = clean != key;
			std::string unique = changed ? clean + "__rs" : clean;
			for( int suffix = 2; used_.count( unique ); ++suffix ) {
				unique = ( changed ? clean + "__rs" : clean ) + std::to_string( suffix );
			}
			used_.insert( unique );
			names_.emplace( key, unique );
			if( unique != key ) {
				Warn( "'" + key + "' is exported as '" + unique + "' (a .RISEscene name cannot hold that character or collides); "
					"expressions that name it in their text are not rewritten." );
			}
			return unique;
		}

		//! A Reference-kind value: "none", an inline numeric literal (one or
		//! more numbers, passed through), or an entity name (sanitised).
		//! `slotCategories` are the categories the slot resolves (null:
		//! unknown); see below.
		std::string Ref( const char* raw, const std::vector<int>* slotCategories = nullptr )
		{
			if( !raw || !raw[0] ) {
				return "none";
			}
			const std::string value( raw );
			// "none" is a sentinel to every Job slot, checked before any
			// lookup; otherwise an entity the export already named wins over
			// a literal reading (Job resolves a name first, then a literal) --
			// but only an entity the SLOT resolves: Job looks the value up in
			// the slot's own managers, so a material named "0.5" leaves a
			// painter slot's "0.5" a literal.
			if( value == "none" ) {
				return value;
			}
			const auto named = names_.find( value );
			if( named != names_.end() ) {
				const auto category = categories_.find( value );
				bool slotResolves = !slotCategories || category == categories_.end();
				for( const int c : category != categories_.end() ? category->second : std::set<int>() ) {
					slotResolves = slotResolves ||
						std::find( slotCategories->begin(), slotCategories->end(), c ) != slotCategories->end();
				}
				if( slotResolves || !IsNumberList( value ) ) {
					return named->second;
				}
			}
			if( IsNumberList( value ) ) {
				return value;
			}
			return Name( raw );
		}

		//! Ref() for a slot of one known category.
		std::string RefOf( const char* raw, const RISE::ChunkCategory category )
		{
			const std::vector<int> cats( 1, static_cast<int>( category ) );
			return Ref( raw, &cats );
		}

		//! Ref() for a scalar-painter slot (see kScalarPainterCategory).
		std::string RefOfScalar( const char* raw );

		//! Copy `source` into the assets folder once and return the absolute
		//! path the scene should reference.
		std::string Asset( const char* source )
		{
			if( !source || !source[0] ) {
				Fail( "export: a file reference is empty" );
				return std::string();
			}
			const std::string key( source );
			const auto found = assets_.find( key );
			if( found != assets_.end() ) {
				return found->second;
			}
			// A relative path is resolved the way the job resolved it when it
			// loaded the file (MediaPathLocator::Find: the path as given,
			// i.e. against the working directory, then each media path), so
			// the copy is the file the render used.
			std::filesystem::path src = std::filesystem::u8path( source );
			if( src.is_relative() ) {
				const RISE::String found = RISE::GlobalMediaPathLocator().Find( source );
				src = std::filesystem::u8path( found.c_str() );
			}
			std::string finalPath;
			const std::filesystem::path dest = NewAssetPath( src.stem().u8string(), src.extension().u8string(), finalPath );
			if( dest.empty() ) {
				return std::string();
			}
			std::error_code ec;
			std::filesystem::copy_file( src, dest, std::filesystem::copy_options::overwrite_existing, ec );
			if( ec ) {
				Fail( "export: cannot copy '" + key + "' into the assets folder: " + ec.message() );
				return std::string();
			}
			assets_.emplace( key, finalPath );
			return finalPath;
		}

		//! A fresh file name in the assets folder.  Returns the STAGING path
		//! the caller writes to (empty on failure) and sets `finalPath` to the
		//! absolute path the scene text must reference.  Uniqueness ignores
		//! case: macOS and Windows filesystems would fold "Wood.png" and
		//! "wood.png" into one file.
		std::filesystem::path NewAssetPath( const std::string& stem_hint, const std::string& ext, std::string& finalPath )
		{
			if( !ok() ) {
				return std::filesystem::path();
			}
			std::error_code ec;
			if( !owns_stage_ ) {
				// Created here, exactly once: never write into a folder this
				// export did not make (the constructor refused a foreign one).
				if( !std::filesystem::create_directory( stage_dir_, ec ) || ec ) {
					Fail( "export: cannot create the assets folder '" + stage_dir_.u8string() + "': " +
						( ec ? ec.message() : std::string( "it already exists" ) ) );
					return std::filesystem::path();
				}
				owns_stage_ = true;
				std::ofstream marker( stage_dir_ / StagingMarker(), std::ios::trunc );
				marker << "RISE Blender export staging folder\n";
			}
			const std::string stem = SanitizeFileStem( stem_hint );
			std::string file = stem + ext;
			for( int suffix = 2; used_assets_.count( Fold( file ) ); ++suffix ) {
				file = stem + "_" + std::to_string( suffix ) + ext;
			}
			used_assets_.insert( Fold( file ) );
			finalPath = std::filesystem::absolute( assets_dir_ / file, ec ).lexically_normal().u8string();
			return stage_dir_ / file;
		}

		static std::string Fold( std::string text )
		{
			for( char& c : text ) {
				c = ascii_lower( c );
			}
			return text;
		}

		//! The full scene text: header, then every committed chunk.
		std::string Text() const
		{
			return std::string( "RISE ASCII SCENE 7\n"
				"# Exported from Blender by the RISE Render Engine add-on (bridge ABI v" ) +
				std::to_string( RISE_BLENDER_API_VERSION ) + ").\n"
				"# Built by the same translation as a render: see rise_blender_export_scene.\n\n" + Body();
		}

		std::string Body() const
		{
			std::string out;
			for( const Entry& e : entries_ ) {
				out += e.text;
			}
			return out;
		}

		//! True when `value` can be written as a param value verbatim.
		static bool ValueIsWritable( const std::string& value )
		{
			if( value.empty() ) {
				return false;
			}
			if( value.find_first_of( "#{}\n\r" ) != std::string::npos || value.find( "/*" ) != std::string::npos ) {
				return false;
			}
			// The lexer splits a value at whitespace and rejoins the tokens with
			// ONE space, so a tab or a run of spaces would not survive the
			// round trip (a path "My  Renders" would load as "My Renders").
			if( value.find( '\t' ) != std::string::npos || value.find( "  " ) != std::string::npos ) {
				return false;
			}
			return !ascii_space( static_cast<unsigned char>( value.front() ) ) &&
				!ascii_space( static_cast<unsigned char>( value.back() ) );
		}

		static bool ParseNumber( const std::string& token, double& out )
		{
			if( token.empty() ) {
				return false;
			}
			char* end = 0;
			out = std::strtod( token.c_str(), &end );
			return end && *end == '\0' && end != token.c_str();
		}

		static bool IsNumberList( const std::string& value )
		{
			size_t pos = 0;
			bool any = false;
			while( pos < value.size() ) {
				while( pos < value.size() && ascii_space( static_cast<unsigned char>( value[pos] ) ) ) {
					++pos;
				}
				if( pos >= value.size() ) {
					break;
				}
				size_t end = pos;
				while( end < value.size() && !ascii_space( static_cast<unsigned char>( value[end] ) ) ) {
					++end;
				}
				double ignored = 0.0;
				if( !ParseNumber( value.substr( pos, end - pos ), ignored ) ) {
					return false;
				}
				any = true;
				pos = end;
			}
			return any;
		}

		static std::string SanitizeFileStem( const std::string& raw )
		{
			std::string out;
			for( const char c : raw ) {
				const unsigned char u = static_cast<unsigned char>( c );
				out.push_back( ( ascii_alnum( u ) || c == '_' || c == '-' || c == '.' ) ? c : '_' );
			}
			if( out.empty() ) {
				return std::string( "asset" );
			}
			// Windows reserves these device names in every folder, with or
			// without an extension ("CON.risemesh" cannot be created).
			std::string base = out.substr( 0, out.find( '.' ) );
			for( char& ch : base ) ch = ascii_lower( ch );
			static const char* const kReserved[] = { "con", "prn", "aux", "nul",
				"com0", "com1", "com2", "com3", "com4", "com5", "com6", "com7", "com8", "com9",
				"lpt0", "lpt1", "lpt2", "lpt3", "lpt4", "lpt5", "lpt6", "lpt7", "lpt8", "lpt9" };
			for( const char* reserved : kReserved ) {
				if( base == reserved ) {
					return "_" + out;
				}
			}
			return out;
		}

	private:
		struct Entry {
			std::string key;
			std::string text;
		};
		std::filesystem::path scene_path_;
		std::filesystem::path assets_dir_;
		std::filesystem::path stage_dir_;
		bool owns_stage_ = false;	// this export created stage_dir_
		std::filesystem::path old_dir_;
		std::string stem_;
		std::vector<Entry> entries_;
		std::string error_;
		std::vector<std::string> warnings_;
		std::map<std::string, std::string> names_;
		std::map<std::string, std::set<int>> categories_;	// raw name -> ChunkCategories of the entities so named
		std::unordered_set<std::string> used_;
		std::map<std::string, std::string> assets_;
		std::unordered_set<std::string> used_assets_;
	};

	//! Non-null only while rise_blender_export_scene runs (on its thread).
	thread_local SceneTextRecorder* t_scene_recorder = 0;

	//! Every chunk keyword's parameter names and default hints, from the
	//! parsers themselves (ChunkParserRegistry::Describe()), so the export
	//! checks each line it writes against what the chunk really accepts.
	const std::map<std::string, std::map<std::string, std::string>>& ChunkParameterTable()
	{
		static const std::map<std::string, std::map<std::string, std::string>> table = [] {
			std::map<std::string, std::map<std::string, std::string>> out;
			for( const RISE::ChunkParserEntry& entry : RISE::CreateAllChunkParsers() ) {
				std::map<std::string, std::string>& params = out[entry.keyword];
				for( const RISE::ParameterDescriptor& p : entry.parser->Describe().parameters ) {
					params.emplace( p.name, p.defaultValueHint );
				}
			}
			return out;
		}();
		return table;
	}

	//! keyword -> its chunk category; keyword -> param -> the categories a
	//! Reference param resolves (from the chunk descriptors).  Colour and
	//! scalar painters share ChunkCategory::Painter but live in different
	//! Job managers (a scalar slot resolves scalar painters only), so a
	//! `scalar_painter` and a Scalar-pipe slot use a category of their own.
	constexpr int kScalarPainterCategory = 1000;

	inline std::string SceneTextRecorder::RefOfScalar( const char* raw )
	{
		const std::vector<int> cats( 1, kScalarPainterCategory );
		return Ref( raw, &cats );
	}

	struct ChunkReferenceInfo {
		std::map<std::string, int> category;
		std::map<std::string, std::map<std::string, std::vector<int>>> slots;
	};

	const ChunkReferenceInfo& ChunkReferenceTable()
	{
		static const ChunkReferenceInfo info = [] {
			ChunkReferenceInfo out;
			for( const RISE::ChunkParserEntry& entry : RISE::CreateAllChunkParsers() ) {
				const RISE::ChunkDescriptor& d = entry.parser->Describe();
				out.category[entry.keyword] = entry.keyword == "scalar_painter" ? kScalarPainterCategory : static_cast<int>( d.category );
				for( const RISE::ParameterDescriptor& p : d.parameters ) {
					if( p.kind != RISE::ValueKind::Reference ) {
						continue;
					}
					std::vector<int>& cats = out.slots[entry.keyword][p.name];
					if( p.semantics.pipe == RISE::ParameterPipe::Scalar ) {
						cats.push_back( kScalarPainterCategory );
						continue;
					}
					for( const RISE::ChunkCategory c : p.referenceCategories ) {
						cats.push_back( static_cast<int>( c ) );
					}
					// Declared on the Color pipe, but Job resolves them scalar
					// painter first (ResolveRotationPainterDual): both apply.
					if( p.name == "tangent_rotation" || p.name == "anisotropy_rotation" ) {
						cats.push_back( kScalarPainterCategory );
					}
				}
			}
			return out;
		}();
		return info;
	}

	bool SameAsDefault( const std::string& value, const std::string& hint );

	//! For a parameter a lenient chunk lacks: is the bridge's value the one
	//! every chunk that HAS the parameter defaults to (so dropping it loses
	//! nothing)?  Looked up across all rasterizer chunks.
	bool IsRendererDefault( const char* param, const std::string& value )
	{
		bool any = false;
		for( const auto& chunk : ChunkParameterTable() ) {
			const std::string& kw = chunk.first;
			if( kw.size() < 11 || kw.compare( kw.size() - 11, 11, "_rasterizer" ) != 0 ) {
				continue;
			}
			const auto known = chunk.second.find( param );
			if( known != chunk.second.end() && !known->second.empty() ) {
				if( !SameAsDefault( value, known->second ) ) {
					return false;	// some chunk that has it defaults to something else
				}
				any = true;
			}
		}
		return any;
	}

	bool SameAsDefault( const std::string& value, const std::string& hint )
	{
		if( hint.empty() ) {
			return false;
		}
		std::string a = value, b = hint;
		for( char& c : a ) c = ascii_lower( c );
		for( char& c : b ) c = ascii_lower( c );
		if( a == b ) {
			return true;
		}
		// to_hint() writes UINT_MAX (a bounce cap's "no limit") as "unlimited".
		if( b == "unlimited" ) {
			return a == std::to_string( UINT_MAX );
		}
		std::istringstream va( value ), vb( hint );
		double x = 0.0, y = 0.0;
		bool any = false;
		while( va >> x ) {
			if( !( vb >> y ) || x != y ) {
				return false;
			}
			any = true;
		}
		// The hint must hold nothing after its numbers: one with trailing
		// prose ("0.0001 (grow) / 1.0 (file)") is not a plain default.
		vb >> std::ws;
		return any && va.eof() && vb.eof();
	}

	//! One chunk under construction.  Nothing reaches the scene text until
	//! Commit(), which the translation calls after the job call it mirrors
	//! succeeded; an abandoned chunk (a failure path) leaves no trace.
	class ChunkText
	{
	public:
		ChunkText( SceneTextRecorder& rec, const char* keyword )
			: rec_( rec ), keyword_( keyword ? keyword : "" )
		{
			text_ = keyword_ + "\n{\n";
		}

		//! Rasterizer chunks differ in which shared parameter groups they
		//! accept; a lenient chunk drops a line its keyword does not accept
		//! (warning when the bridge's value is not that chunk's default)
		//! instead of failing the export.
		ChunkText& Lenient() { lenient_ = true; return *this; }

		ChunkText& Raw( const char* param, const std::string& value )
		{
			if( !keyword_.empty() ) {
				const auto& table = ChunkParameterTable();
				const auto chunk = table.find( keyword_ );
				if( chunk == table.end() ) {
					rec_.Fail( "export: internal error: no chunk parser for `" + keyword_ + "`" );
					return *this;
				}
				const auto known = chunk->second.find( param );
				if( known == chunk->second.end() ) {
					if( !lenient_ ) {
						rec_.Fail( "export: internal error: `" + keyword_ + "` has no parameter `" + param + "`" );
					} else if( !IsRendererDefault( param, value ) ) {
						rec_.Warn( "The " + keyword_ + " chunk has no `" + param + "` setting; the render's value (" + value +
							") is not carried by the exported scene." );
					}
					return *this;
				}
				if( lenient_ && SameAsDefault( value, known->second ) ) {
					return *this;	// the parser default: keep the file short
				}
			}
			if( !SceneTextRecorder::ValueIsWritable( value ) ) {
				rec_.Fail( std::string( "export: the value of `" ) + param + "` cannot be written in a .RISEscene (it is empty, or contains '#', '{', '}', '/*', a line break, a tab or two spaces in a row): " + value );
				return *this;
			}
			text_ += "\t";
			text_ += param;
			text_ += "\t";
			text_ += value;
			text_ += "\n";
			return *this;
		}

		ChunkText& Name( const char* param, const char* entity )
		{
			const auto& categories = ChunkReferenceTable().category;
			const auto found = categories.find( keyword_ );
			return Raw( param, rec_.Name( entity, found == categories.end() ? -1 : found->second ) );
		}
		ChunkText& Ref( const char* param, const char* value )
		{
			const auto& slots = ChunkReferenceTable().slots;
			const auto chunk = slots.find( keyword_ );
			const std::vector<int>* cats = nullptr;
			if( chunk != slots.end() ) {
				const auto slot = chunk->second.find( param );
				cats = slot == chunk->second.end() ? nullptr : &slot->second;
			}
			return Raw( param, rec_.Ref( value, cats ) );
		}
		ChunkText& Str( const char* param, const std::string& value ) { return Raw( param, value ); }
		ChunkText& File( const char* param, const char* source ) { return Raw( param, rec_.Asset( source ) ); }
		ChunkText& Bool( const char* param, const bool value ) { return Raw( param, value ? "TRUE" : "FALSE" ); }
		ChunkText& UInt( const char* param, const unsigned long long value ) { return Raw( param, std::to_string( value ) ); }

		ChunkText& Num( const char* param, const double value )
		{
			if( !std::isfinite( value ) ) {
				rec_.Fail( std::string( "export: `" ) + param + "` is not a finite number" );
				return *this;
			}
			return Raw( param, Format( value ) );
		}

		ChunkText& Vec( const char* param, const double* values, const int count )
		{
			std::string text;
			for( int i = 0; i < count; ++i ) {
				if( !std::isfinite( values[i] ) ) {
					rec_.Fail( std::string( "export: `" ) + param + "` has a non-finite component" );
					return *this;
				}
				if( i ) {
					text += " ";
				}
				text += Format( values[i] );
			}
			return Raw( param, text );
		}

		//! `key` names the entity for a later SceneTextRecorder::Amend.
		void Commit( const std::string& key = std::string() ) { rec_.Append( key, text_ + "}\n\n" ); }
		void CommitBefore( const std::string& before ) { rec_.InsertBefore( before, std::string(), text_ + "}\n\n" ); }

		//! The param lines alone, for SceneTextRecorder::Amend.
		std::string Lines() const
		{
			const size_t open = text_.find( "{\n" );
			return open == std::string::npos ? std::string() : text_.substr( open + 2 );
		}

		//! A decimal that reads back to the same double: 17 significant digits
		//! always round-trip (not the SHORTEST such string -- 0.1 is written
		//! 0.10000000000000001), so the derived job gets identical bits.
		static std::string Format( const double value )
		{
			char buffer[64];
			std::snprintf( buffer, sizeof( buffer ), "%.17g", value );
			return buffer;
		}

	private:
		SceneTextRecorder& rec_;
		std::string keyword_;
		std::string text_;
		bool lenient_ = false;
	};

	//! `rec::` wraps each IJobPriv registration the translation uses: it makes
	//! the call and, when it succeeds during an export, records the chunk
	//! whose parser (ChunkParserRegistry.cpp) makes the SAME call with the
	//! SAME arguments.  One mapping per job method, defined here once.  The
	//! record_* functions cover objects the translation registers in a
	//! manager directly (scalar-painter wrappers, piecewise curves, the bump
	//! modifier); they only record, after the caller's own AddItem worked.
	namespace rec
	{
		SceneTextRecorder* Active() { return t_scene_recorder; }
		std::string DegreesExact( const double radians );

		const char* TextureColorSpaceName( const char code )
		{
			switch( code ) {
			case 1: return "sRGB";
			case 2: return "ROMMRGB_Linear";
			case 3: return "ProPhotoRGB";
			default: return "Rec709RGB_Linear";
			}
		}

		void TextureSampling( ChunkText& c, const char filter_type, const bool lowmemory,
			const double scale[3], const double shift[3], const char wrap_s, const char wrap_t )
		{
			static const char* const kFilters[] = { "nearest", "bilinear", "catmull-rom", "cubic-bspline" };
			static const char* const kWraps[] = { "clamp", "repeat", "mirrored_repeat" };
			if( filter_type < 0 || filter_type > 3 ) {
				Active()->Fail( "export: texture filter type " + std::to_string( int( filter_type ) ) + " has no scene-language name" );
				return;
			}
			c.Str( "filter_type", kFilters[int( filter_type )] );
			c.Bool( "lowmemory", lowmemory );
			c.Vec( "scale", scale, 3 );
			c.Vec( "shift", shift, 3 );
			c.Str( "wrap_s", kWraps[( wrap_s >= 0 && wrap_s <= 2 ) ? wrap_s : 0] );
			c.Str( "wrap_t", kWraps[( wrap_t >= 0 && wrap_t <= 2 ) ? wrap_t : 0] );
		}

		// ---- painters -------------------------------------------------------

		bool AddUniformColorPainter( RISE::IJobPriv& job, const char* name, const double pel[3], const char* cspace )
		{
			if( !job.AddUniformColorPainter( name, pel, cspace ) ) return false;
			if( SceneTextRecorder* r = Active() ) {
				ChunkText c( *r, "uniformcolor_painter" );
				c.Name( "name", name ).Vec( "color", pel, 3 ).Str( "colorspace", cspace ? cspace : "Rec709RGB_Linear" );
				c.Commit();
			}
			return true;
		}

		template<class Add>
		bool TexturePainter( const char* keyword, const bool has_color_space, Add add,
			const char* name, const char* filename, const char color_space, const char filter_type, const bool lowmemory,
			const double scale[3], const double shift[3], const char wrap_s, const char wrap_t )
		{
			if( !add() ) return false;
			if( SceneTextRecorder* r = Active() ) {
				ChunkText c( *r, keyword );
				c.Name( "name", name ).File( "file", filename );
				if( has_color_space ) {
					c.Str( "color_space", TextureColorSpaceName( color_space ) );
				}
				TextureSampling( c, filter_type, lowmemory, scale, shift, wrap_s, wrap_t );
				c.Commit();
			}
			return true;
		}

		bool AddPNGTexturePainter( RISE::IJobPriv& job, const char* name, const char* file, const char cs, const char ft,
			const bool lowmem, const double scale[3], const double shift[3], const char ws, const char wt )
		{
			return TexturePainter( "png_painter", true, [&] { return job.AddPNGTexturePainter( name, file, cs, ft, lowmem, scale, shift, ws, wt ); },
				name, file, cs, ft, lowmem, scale, shift, ws, wt );
		}
		bool AddJPEGTexturePainter( RISE::IJobPriv& job, const char* name, const char* file, const char cs, const char ft,
			const bool lowmem, const double scale[3], const double shift[3], const char ws, const char wt )
		{
			return TexturePainter( "jpg_painter", true, [&] { return job.AddJPEGTexturePainter( name, file, cs, ft, lowmem, scale, shift, ws, wt ); },
				name, file, cs, ft, lowmem, scale, shift, ws, wt );
		}
#ifndef NO_EXR_SUPPORT
		bool AddEXRTexturePainter( RISE::IJobPriv& job, const char* name, const char* file, const char cs, const char ft,
			const bool lowmem, const double scale[3], const double shift[3], const char ws, const char wt )
		{
			return TexturePainter( "exr_painter", true, [&] { return job.AddEXRTexturePainter( name, file, cs, ft, lowmem, scale, shift, ws, wt ); },
				name, file, cs, ft, lowmem, scale, shift, ws, wt );
		}
#endif
#ifndef NO_TIFF_SUPPORT
		bool AddTIFFTexturePainter( RISE::IJobPriv& job, const char* name, const char* file, const char cs, const char ft,
			const bool lowmem, const double scale[3], const double shift[3], const char ws, const char wt )
		{
			return TexturePainter( "tiff_painter", true, [&] { return job.AddTIFFTexturePainter( name, file, cs, ft, lowmem, scale, shift, ws, wt ); },
				name, file, cs, ft, lowmem, scale, shift, ws, wt );
		}
#endif
		bool AddHDRTexturePainter( RISE::IJobPriv& job, const char* name, const char* file, const char ft,
			const bool lowmem, const double scale[3], const double shift[3], const char ws, const char wt )
		{
			return TexturePainter( "hdr_painter", false, [&] { return job.AddHDRTexturePainter( name, file, ft, lowmem, scale, shift, ws, wt ); },
				name, file, 0, ft, lowmem, scale, shift, ws, wt );
		}

		bool AddBlendPainter( RISE::IJobPriv& job, const char* name, const char* a, const char* b, const char* mask )
		{
			if( !job.AddBlendPainter( name, a, b, mask ) ) return false;
			if( SceneTextRecorder* r = Active() ) {
				ChunkText c( *r, "blend_painter" );
				c.Name( "name", name ).Ref( "colora", a ).Ref( "colorb", b ).Ref( "mask", mask );
				c.Commit();
			}
			return true;
		}

		bool AddUVTransformPainter( RISE::IJobPriv& job, const char* name, const char* source,
			const double ou, const double ov, const double rotation, const double su, const double sv )
		{
			if( !job.AddUVTransformPainter( name, source, ou, ov, rotation, su, sv ) ) return false;
			if( SceneTextRecorder* r = Active() ) {
				ChunkText c( *r, "uv_transform_painter" );
				c.Name( "name", name ).Ref( "source", source ).Num( "offset_u", ou ).Num( "offset_v", ov )
					.Str( "rotation", DegreesExact( rotation ) ).Num( "scale_u", su ).Num( "scale_v", sv );
				c.Commit();
			}
			return true;
		}

		//! Expression whitespace outside string literals is not significant,
		//! but the scene lexer collapses runs of it (and ValueIsWritable then
		//! refuses the value): collapse them to one space and trim, leaving
		//! the inside of "..." untouched.
		std::string ExpressionText( const char* raw )
		{
			std::string out;
			bool inString = false, pendingSpace = false;
			for( const char* p = raw ? raw : ""; *p; ++p ) {
				const char c = *p;
				if( inString ) {
					out.push_back( c );
					if( c == '\\' && p[1] ) {
						out.push_back( *++p );
					} else if( c == '"' ) {
						inString = false;
					}
					continue;
				}
				if( c == ' ' || c == '\t' ) {
					pendingSpace = !out.empty();
					continue;
				}
				if( pendingSpace ) {
					out.push_back( ' ' );
					pendingSpace = false;
				}
				out.push_back( c );
				inString = c == '"';
			}
			return out;
		}

		bool AddExpressionPainter( RISE::IJobPriv& job, const char* name, const char* expr,
			const char* const* defs, const unsigned int numDefs )
		{
			if( !job.AddExpressionPainter( name, expr, nullptr, 0, defs, numDefs, 0.0, 0.0 ) ) return false;
			if( SceneTextRecorder* r = Active() ) {
				ChunkText c( *r, "expression_painter" );
				c.Name( "name", name );
				for( unsigned int i = 0; i < numDefs; ++i ) {
					c.Str( "def", ExpressionText( defs[i] ) );
				}
				c.Str( "expr", ExpressionText( expr ) );
				c.Commit();
			}
			return true;
		}

		// ---- scalar painters (record-only: the caller registered them) -----

		void RecordChannelScalar( const std::string& name, const char* source, const unsigned int channel,
			const double scale, const double bias )
		{
			if( SceneTextRecorder* r = Active() ) {
				static const char* const kChannels[] = { "R", "G", "B", "A" };
				ChunkText c( *r, "scalar_painter" );
				c.Name( "name", name.c_str() ).Ref( "painter", source ).Str( "channel", kChannels[channel < 4 ? channel : 0] )
					.Num( "scale", scale ).Num( "bias", bias );
				c.Commit();
			}
		}

		void RecordRGBScalar( const std::string& name, const char* source, const double scale, const double bias )
		{
			if( SceneTextRecorder* r = Active() ) {
				ChunkText c( *r, "scalar_painter" );
				c.Name( "name", name.c_str() ).Ref( "painter", source ).Str( "channel", "RGB" )
					.Num( "scale", scale ).Num( "bias", bias );
				c.Commit();
			}
		}

		void RecordClampedChannelScalar( const std::string& name, const char* source, const unsigned int channel,
			const double scale, const double bias, const double lo, const double hi, const double nanValue, const bool square )
		{
			if( SceneTextRecorder* r = Active() ) {
				static const char* const kChannels[] = { "R", "G", "B", "A" };
				ChunkText c( *r, "scalar_painter" );
				c.Name( "name", name.c_str() ).Ref( "painter", source ).Str( "channel", kChannels[channel < 4 ? channel : 0] )
					.Num( "scale", scale ).Num( "bias", bias ).Num( "clamp_min", lo ).Num( "clamp_max", hi ).Num( "nan_value", nanValue )
					.Bool( "square", square );
				c.Commit();
			}
		}

		void RecordMultiplyScalar( const std::string& name, const std::string& a, const std::string& b )
		{
			if( SceneTextRecorder* r = Active() ) {
				ChunkText c( *r, "scalar_painter" );
				c.Name( "name", name.c_str() ).Str( "multiply", r->Name( a.c_str() ) + " " + r->Name( b.c_str() ) );
				c.Commit();
			}
		}

		void RecordFunction2DScalar( const std::string& name, const char* function2d )
		{
			if( SceneTextRecorder* r = Active() ) {
				ChunkText c( *r, "scalar_painter" );
				c.Name( "name", name.c_str() ).Ref( "function2d", function2d );
				c.Commit();
			}
		}

		//! A piecewise-linear spectral curve has no inline form; its samples
		//! go to a two-column `nm value` sidecar (the `scalar_painter file`
		//! form), written with 17 significant digits so they read back exactly.
		void RecordPiecewiseScalar( const std::string& name, const std::vector<std::pair<RISE::Scalar, RISE::Scalar>>& samples )
		{
			SceneTextRecorder* r = Active();
			if( !r ) {
				return;
			}
			std::string finalPath;
			const std::filesystem::path file = r->NewAssetPath( name, ".spd", finalPath );
			if( file.empty() ) {
				return;
			}
			{
				std::ofstream out( file, std::ios::trunc );
				out << "# piecewise-linear samples (nm value), written by the RISE Blender export\n";
				char line[96];
				for( const auto& sample : samples ) {
					std::snprintf( line, sizeof( line ), "%.17g %.17g\n", double( sample.first ), double( sample.second ) );
					out << line;
				}
				if( !out ) {
					r->Fail( "export: cannot write the spectral curve file '" + file.string() + "'" );
					return;
				}
			}
			ChunkText c( *r, "scalar_painter" );
			c.Name( "name", name.c_str() ).Str( "file", finalPath );
			c.Commit();
		}

		bool AddPainterChannelScalarPainter( RISE::IJobPriv& job, const char* name, const char* source,
			const char channel, const double scale, const double bias )
		{
			if( !job.AddPainterChannelScalarPainter( name, source, channel, scale, bias ) ) return false;
			RecordChannelScalar( name, source, static_cast<unsigned int>( channel ), scale, bias );
			return true;
		}

		// ---- modifiers ------------------------------------------------------

		bool AddNormalMapModifier( RISE::IJobPriv& job, const char* name, const char* painter, const double scale )
		{
			if( !job.AddNormalMapModifier( name, painter, scale ) ) return false;
			if( SceneTextRecorder* r = Active() ) {
				ChunkText c( *r, "normal_map_modifier" );
				c.Name( "name", name ).Ref( "normal_map", painter ).Num( "scale", scale );
				c.Commit();
			}
			return true;
		}

		void RecordReliefModifier( const char* name, const char* height, const double scale, const char* domain, const double step )
		{
			if( SceneTextRecorder* r = Active() ) {
				ChunkText c( *r, "relief_modifier" );
				c.Name( "name", name ).Ref( "height", height ).Num( "scale", scale ).Str( "domain", domain ).Num( "step", step );
				c.Commit();
			}
		}

		bool AddReliefModifier( RISE::IJobPriv& job, const char* name, const char* height, const double scale,
			const char* domain, const double step )
		{
			if( !job.AddReliefModifier( name, height, scale, domain, step ) ) return false;
			RecordReliefModifier( name, height, scale, domain, step );
			return true;
		}

		bool AddModifierStack( RISE::IJobPriv& job, const char* name, const char** members, const unsigned int count )
		{
			if( !job.AddModifierStack( name, members, count ) ) return false;
			if( SceneTextRecorder* r = Active() ) {
				ChunkText c( *r, "modifier_stack" );
				c.Name( "name", name );
				for( unsigned int i = 0; i < count; ++i ) {
					c.Ref( "modifier", members[i] );
				}
				c.Commit();
			}
			return true;
		}

		bool AddBlendedModifier( RISE::IJobPriv& job, const char* name, const char* a, const char* b, const char* weight )
		{
			if( !job.AddBlendedModifier( name, a, b, weight ) ) return false;
			if( SceneTextRecorder* r = Active() ) {
				ChunkText c( *r, "blended_modifier" );
				c.Name( "name", name ).Ref( "modifier_a", a ).Ref( "modifier_b", b ).Ref( "weight", weight );
				c.Commit();
			}
			return true;
		}

		// ---- materials ------------------------------------------------------

		std::string MaterialKey( const char* name ) { return std::string( "material/" ) + ( name ? name : "" ); }

		bool AddNullBoundaryMaterial( RISE::IJobPriv& job, const char* name )
		{
			if( !job.AddNullBoundaryMaterial( name ) ) return false;
			if( SceneTextRecorder* r = Active() ) {
				ChunkText c( *r, "null_boundary_material" );
				c.Name( "name", name );
				c.Commit( MaterialKey( name ) );
			}
			return true;
		}

		bool AddLambertianMaterial( RISE::IJobPriv& job, const char* name, const char* ref )
		{
			if( !job.AddLambertianMaterial( name, ref ) ) return false;
			if( SceneTextRecorder* r = Active() ) {
				ChunkText c( *r, "lambertian_material" );
				c.Name( "name", name ).Ref( "reflectance", ref );
				c.Commit( MaterialKey( name ) );
			}
			return true;
		}

		void GGXChunk( const char* name, const char* rd, const char* rs, const char* ax, const char* ay,
			const char* ior, const char* ext, const char* emissive, const double emissive_scale,
			const char* fresnel, const char* tangent, const char* film_ior, const char* film_ext, const char* film_thick )
		{
			SceneTextRecorder* r = Active();
			if( !r ) return;
			ChunkText c( *r, "ggx_material" );
			c.Name( "name", name ).Ref( "rd", rd ).Ref( "rs", rs ).Ref( "alphax", ax ).Ref( "alphay", ay )
				.Ref( "ior", ior ).Ref( "extinction", ext );
			if( emissive && std::strcmp( emissive, "none" ) != 0 ) {
				c.Ref( "emissive", emissive ).Num( "emissive_scale", emissive_scale );
			}
			c.Str( "fresnel_mode", fresnel ? fresnel : "conductor" );
			c.Ref( "tangent_rotation", tangent ).Ref( "film_ior", film_ior ).Ref( "film_extinction", film_ext )
				.Ref( "film_thickness", film_thick );
			c.Commit( MaterialKey( name ) );
		}

		bool AddGGXMaterial( RISE::IJobPriv& job, const char* name, const char* rd, const char* rs, const char* ax,
			const char* ay, const char* ior, const char* ext )
		{
			if( !job.AddGGXMaterial( name, rd, rs, ax, ay, ior, ext ) ) return false;
			GGXChunk( name, rd, rs, ax, ay, ior, ext, "none", 1.0, "conductor", "none", "none", "none", "none" );
			return true;
		}

		bool AddGGXEmissiveMaterial( RISE::IJobPriv& job, const char* name, const char* rd, const char* rs, const char* ax,
			const char* ay, const char* ior, const char* ext, const char* emissive, const double emissive_scale,
			const char* fresnel, const char* tangent, const char* film_ior, const char* film_ext, const char* film_thick )
		{
			if( !job.AddGGXEmissiveMaterial( name, rd, rs, ax, ay, ior, ext, emissive, emissive_scale,
					fresnel, tangent, film_ior, film_ext, film_thick ) ) return false;
			// With emissive "none" the parser takes AddGGXMaterial, whose
			// material is bit-identical (GGXMaterial's emissive constructor
			// with no emitter); only the job's composed-material bookkeeping
			// differs, which nothing in a render reads.
			GGXChunk( name, rd, rs, ax, ay, ior, ext, emissive, emissive_scale, fresnel, tangent, film_ior, film_ext, film_thick );
			return true;
		}

		bool AddDielectricMaterial( RISE::IJobPriv& job, const char* name, const char* tau, const char* ior, const char* scat,
			const bool hg, const RISE::Scalar* arN = 0, const RISE::Scalar* arK = 0, const RISE::Scalar* arT = 0,
			const unsigned int layers = 0 )
		{
			if( !job.AddDielectricMaterial( name, tau, ior, scat, hg, arN, arK, arT, layers ) ) return false;
			if( SceneTextRecorder* r = Active() ) {
				ChunkText c( *r, "dielectric_material" );
				c.Name( "name", name ).Ref( "tau", tau ).Ref( "ior", ior ).Ref( "scattering", scat ).Bool( "henyey-greenstein", hg );
				for( unsigned int i = 0; i < layers; ++i ) {
					const double layer[3] = { double( arN[i] ), double( arT[i] ), double( arK[i] ) };
					c.Vec( "ar_layer", layer, 3 );
				}
				c.Commit( MaterialKey( name ) );
			}
			return true;
		}

		bool AddRoughDielectricMaterial( RISE::IJobPriv& job, const char* name, const char* ior, const char* ax, const char* ay )
		{
			if( !job.AddRoughDielectricMaterial( name, ior, ax, ay ) ) return false;
			if( SceneTextRecorder* r = Active() ) {
				ChunkText c( *r, "rough_dielectric_material" );
				c.Name( "name", name ).Ref( "ior", ior ).Ref( "alphax", ax ).Ref( "alphay", ay );
				c.Commit( MaterialKey( name ) );
			}
			return true;
		}

		bool AddDiffuseTransmissionMaterial( RISE::IJobPriv& job, const char* name, const char* refl, const char* trans )
		{
			if( !job.AddDiffuseTransmissionMaterial( name, refl, trans ) ) return false;
			if( SceneTextRecorder* r = Active() ) {
				ChunkText c( *r, "diffuse_transmission_material" );
				c.Name( "name", name ).Ref( "reflectance", refl ).Ref( "transmittance", trans );
				c.Commit( MaterialKey( name ) );
			}
			return true;
		}

		bool AddOrenNayarMaterialModel( RISE::IJobPriv& job, const char* name, const char* refl, const char* rough, const char* model )
		{
			if( !job.AddOrenNayarMaterialModel( name, refl, rough, model ) ) return false;
			if( SceneTextRecorder* r = Active() ) {
				ChunkText c( *r, "orennayar_material" );
				c.Name( "name", name ).Ref( "reflectance", refl ).Ref( "roughness", rough ).Str( "model", model );
				c.Commit( MaterialKey( name ) );
			}
			return true;
		}

		bool AddPBRMetallicRoughnessMaterial( RISE::IJobPriv& job, const char* name, const char* base, const char* metallic,
			const char* rough, const double ior, const char* emissive, const double emissive_scale,
			const char* spec_factor, const char* spec_color, const char* aniso, const char* aniso_rot )
		{
			if( !job.AddPBRMetallicRoughnessMaterial( name, base, metallic, rough, ior, emissive, emissive_scale,
					spec_factor, spec_color, aniso, aniso_rot ) ) return false;
			if( SceneTextRecorder* r = Active() ) {
				ChunkText c( *r, "pbr_metallic_roughness_material" );
				c.Name( "name", name ).Ref( "base_color", base ).Ref( "metallic", metallic ).Ref( "roughness", rough )
					.Num( "ior", ior ).Ref( "emissive", emissive ).Num( "emissive_scale", emissive_scale )
					.Ref( "specular_factor", spec_factor ).Ref( "specular_color", spec_color )
					.Ref( "anisotropy_factor", aniso ).Ref( "anisotropy_rotation", aniso_rot );
				c.Commit( MaterialKey( name ) );
			}
			return true;
		}

		bool AddFabricMaterial( RISE::IJobPriv& job, const char* name, const char* fabric, const char* base,
			const char* sheen_color, const char* sheen_rough, const char* weave )
		{
			if( !job.AddFabricMaterial( name, fabric, base, sheen_color, sheen_rough, weave ) ) return false;
			if( SceneTextRecorder* r = Active() ) {
				ChunkText c( *r, "fabric_material" );
				c.Name( "name", name ).Str( "fabric", fabric ).Ref( "base", base ).Ref( "sheen_color", sheen_color )
					.Ref( "sheen_roughness", sheen_rough ).Ref( "weave_rotation", weave );
				c.Commit( MaterialKey( name ) );
			}
			return true;
		}

		bool AddCoatedMaterialEx( RISE::IJobPriv& job, const char* name, const char* base, const char* weight,
			const char* ior, const char* rough, const char* thickness, const char* absorption, const char* tint,
			const char* normal, const double normal_scale )
		{
			if( !job.AddCoatedMaterialEx( name, base, weight, ior, rough, thickness, absorption, tint, normal, normal_scale ) ) return false;
			if( SceneTextRecorder* r = Active() ) {
				ChunkText c( *r, "coated_material" );
				c.Name( "name", name ).Ref( "base", base ).Ref( "coat_weight", weight ).Ref( "coat_ior", ior )
					.Ref( "coat_roughness", rough ).Ref( "coat_thickness", thickness ).Ref( "coat_absorption", absorption )
					.Ref( "coat_tint", tint ).Ref( "coat_normal", normal ).Num( "coat_normal_scale", normal_scale );
				c.Commit( MaterialKey( name ) );
			}
			return true;
		}

		bool AddLambertianLuminaireMaterial( RISE::IJobPriv& job, const char* name, const char* exitance,
			const char* material, const double scale )
		{
			if( !job.AddLambertianLuminaireMaterial( name, exitance, material, scale ) ) return false;
			if( SceneTextRecorder* r = Active() ) {
				ChunkText c( *r, "lambertian_luminaire_material" );
				c.Name( "name", name ).Ref( "exitance", exitance ).Ref( "material", material ).Num( "scale", scale );
				c.Commit( MaterialKey( name ) );
			}
			return true;
		}

		bool AddRandomWalkSSSMaterial( RISE::IJobPriv& job, const char* name, const char* ior, const char* absorption,
			const char* scattering, const char* g, const char* roughness, const char* maxBounces )
		{
			if( !job.AddRandomWalkSSSMaterial( name, ior, absorption, scattering, g, roughness, maxBounces ) ) return false;
			if( SceneTextRecorder* r = Active() ) {
				ChunkText c( *r, "randomwalk_sss_material" );
				c.Name( "name", name ).Ref( "ior", ior ).Ref( "absorption", absorption ).Ref( "scattering", scattering )
					.Str( "g", g ).Str( "roughness", roughness ).Str( "max_bounces", maxBounces );
				c.Commit( MaterialKey( name ) );
			}
			return true;
		}

		bool AddMixMaterial( RISE::IJobPriv& job, const char* name, const char* const* children, const char* const* weights,
			const char* const* modifiers, const unsigned int count, const char* passthrough )
		{
			if( !job.AddMixMaterial( name, children, weights, modifiers, count, passthrough ) ) return false;
			if( SceneTextRecorder* r = Active() ) {
				ChunkText c( *r, "mix_material" );
				c.Name( "name", name );
				for( unsigned int i = 0; i < count; ++i ) {
					std::string line = r->RefOf( children[i], RISE::ChunkCategory::Material ) + " weight " +
						r->RefOfScalar( weights[i] );
					if( modifiers && modifiers[i] && modifiers[i][0] && std::strcmp( modifiers[i], "none" ) != 0 ) {
						line += " modifier " + r->RefOf( modifiers[i], RISE::ChunkCategory::Modifier );
					}
					c.Str( "child", line );
				}
				if( passthrough && passthrough[0] ) {
					c.Str( "passthrough", "weight " + r->RefOfScalar( passthrough ) );
				}
				c.Commit( MaterialKey( name ) );
			}
			return true;
		}

		//! Material alpha is a param of the material chunk itself (every
		//! material parser is wrapped by AlphaMaterialParser), so it amends the
		//! chunk already recorded under `material`.
		bool SetMaterialAlpha( RISE::IJobPriv& job, const char* material, const char* alpha, const char* mode, const double cutoff )
		{
			if( !job.SetMaterialAlpha( material, alpha, mode, cutoff ) ) return false;
			if( SceneTextRecorder* r = Active() ) {
				ChunkText lines( *r, "" );
				// An amend has no chunk keyword for Ref() to read the slot's
				// categories from: name it (a scalar slot, as Job resolves it).
				lines.Raw( "alpha_coverage", r->RefOfScalar( alpha ) ).Str( "alpha_mode", mode ).Num( "alpha_cutoff", cutoff );
				if( !r->Amend( MaterialKey( material ), lines.Lines() ) ) {
					r->Fail( std::string( "export: material alpha has no recorded material chunk for " ) + material );
				}
			}
			return true;
		}

		// ---- shaders --------------------------------------------------------

		bool AddAdvancedShader( RISE::IJobPriv& job, const char* name, const unsigned int count, const char** ops,
			const unsigned int* lo, const unsigned int* hi, const char* operations )
		{
			if( !job.AddAdvancedShader( name, count, ops, lo, hi, operations ) ) return false;
			if( SceneTextRecorder* r = Active() ) {
				ChunkText c( *r, "advanced_shader" );
				c.Name( "name", name );
				for( unsigned int i = 0; i < count; ++i ) {
					c.Str( "shaderop", r->RefOf( ops[i], RISE::ChunkCategory::ShaderOp ) + " " + std::to_string( lo[i] ) + " " + std::to_string( hi[i] ) +
						" " + std::string( 1, operations[i] ) );
				}
				c.Commit();
			}
			return true;
		}

		bool AddStandardShader( RISE::IJobPriv& job, const char* name, const unsigned int count, const char** ops )
		{
			if( !job.AddStandardShader( name, count, ops ) ) return false;
			if( SceneTextRecorder* r = Active() ) {
				ChunkText c( *r, "standard_shader" );
				c.Name( "name", name );
				for( unsigned int i = 0; i < count; ++i ) {
					c.Ref( "shaderop", ops[i] );
				}
				c.Commit();
			}
			return true;
		}

		// ---- film and cameras ----------------------------------------------

		//! The decimal degrees whose parse (strtod * DEG_TO_RAD, as every
		//! angle parser does) gives back exactly `radians`, nudging the
		//! decimal by ulps when the plain conversion is one off.
		std::string DegreesExact( const double radians )
		{
			double degrees = radians * ( 180.0 / RISE::PI );
			for( int attempt = 0; attempt < 16; ++attempt ) {
				const std::string text = ChunkText::Format( degrees );
				const double back = std::strtod( text.c_str(), nullptr ) * RISE::DEG_TO_RAD;
				if( back == radians ) {
					return text;
				}
				degrees = std::nextafter( degrees, back < radians ? HUGE_VAL : -HUGE_VAL );
			}
			if( SceneTextRecorder* r = Active() ) {
				r->Warn( "An angle could not be written as degrees that read back bit-exactly; it may differ in the last digit." );
			}
			return ChunkText::Format( radians * ( 180.0 / RISE::PI ) );
		}

		std::string DegreesVec( const double radians[3] )
		{
			return DegreesExact( radians[0] ) + " " + DegreesExact( radians[1] ) + " " + DegreesExact( radians[2] );
		}

		void SetFilm( RISE::IJobPriv& job, const unsigned int width, const unsigned int height, const double pixel_aspect )
		{
			job.SetFilm( width, height, pixel_aspect );
			if( SceneTextRecorder* r = Active() ) {
				ChunkText c( *r, "film" );
				c.UInt( "width", width ).UInt( "height", height ).Num( "pixelAR", pixel_aspect );
				c.Commit();
			}
		}

		void CameraFrame( ChunkText& c, const double location[3], const double lookat[3], const double up[3] )
		{
			c.Vec( "location", location, 3 ).Vec( "lookat", lookat, 3 ).Vec( "up", up, 3 );
		}

		bool AddPinholeCamera( RISE::IJobPriv& job, const char* name, const double location[3], const double lookat[3],
			const double up[3], const double fov, const double exposure, const double scanning, const double pixel_rate,
			const double orientation[3], const double target[2], const double iso, const double fstop )
		{
			if( !job.AddPinholeCamera( name, location, lookat, up, fov, exposure, scanning, pixel_rate, orientation, target, iso, fstop ) ) return false;
			if( SceneTextRecorder* r = Active() ) {
				ChunkText c( *r, "pinhole_camera" );
				CameraFrame( c, location, lookat, up );
				c.Str( "fov", DegreesExact( fov ) );
				// The bridge passes iso/fstop with zero exposure: the camera
				// treats that as 0 EV (PinholeCamera), which is also what no
				// iso gives, so they are left out (the parser refuses iso
				// without an exposure time).
				c.Commit( "camera/default" );
			}
			return true;
		}

		bool AddOrthographicCamera( RISE::IJobPriv& job, const char* name, const double location[3], const double lookat[3],
			const double up[3], const double vp_scale[2], const double exposure, const double scanning, const double pixel_rate,
			const double orientation[3], const double target[2] )
		{
			if( !job.AddOrthographicCamera( name, location, lookat, up, vp_scale, exposure, scanning, pixel_rate, orientation, target ) ) return false;
			if( SceneTextRecorder* r = Active() ) {
				ChunkText c( *r, "orthographic_camera" );
				CameraFrame( c, location, lookat, up );
				c.Vec( "viewport_scale", vp_scale, 2 );
				c.Commit( "camera/default" );
			}
			return true;
		}

		bool AddFisheyeCamera( RISE::IJobPriv& job, const char* name, const double location[3], const double lookat[3],
			const double up[3], const double exposure, const double scanning, const double pixel_rate,
			const double orientation[3], const double target[2], const double scale )
		{
			if( !job.AddFisheyeCamera( name, location, lookat, up, exposure, scanning, pixel_rate, orientation, target, scale ) ) return false;
			if( SceneTextRecorder* r = Active() ) {
				ChunkText c( *r, "fisheye_camera" );
				CameraFrame( c, location, lookat, up );
				c.Num( "scale", scale );
				c.Commit( "camera/default" );
			}
			return true;
		}

		bool AddThinlensCamera( RISE::IJobPriv& job, const char* name, const double location[3], const double lookat[3],
			const double up[3], const double sensor, const double focal, const double fstop, const double focus,
			const double scene_unit_meters, const double exposure, const double scanning, const double pixel_rate,
			const double orientation[3], const double target[2], const unsigned int blades, const double rotation,
			const double squeeze, const double tilt_x, const double tilt_y, const double shift_x, const double shift_y,
			const double iso )
		{
			if( !job.AddThinlensCamera( name, location, lookat, up, sensor, focal, fstop, focus, scene_unit_meters, exposure,
					scanning, pixel_rate, orientation, target, blades, rotation, squeeze, tilt_x, tilt_y, shift_x, shift_y, iso ) ) return false;
			if( SceneTextRecorder* r = Active() ) {
				// The parser validates what Job does not: say so instead of
				// writing a camera the scene would refuse.
				if( !( fstop > 0.0 ) || !( focus > focal * 0.001 / scene_unit_meters ) ) {
					r->Fail( "export: the depth-of-field camera's f-stop or focus distance is outside what a .RISEscene camera accepts "
						"(f-stop must be > 0 and the focus distance beyond the focal length)" );
					return true;
				}
				if( scene_unit_meters != 1.0 ) {
					ChunkText options( *r, "scene_options" );
					options.Num( "scene_unit", scene_unit_meters );
					options.Commit();
				}
				ChunkText c( *r, "thinlens_camera" );
				CameraFrame( c, location, lookat, up );
				c.Num( "sensor_size", sensor ).Num( "focal_length", focal ).Num( "fstop", fstop ).Num( "focus_distance", focus )
					.UInt( "aperture_blades", blades ).Str( "aperture_rotation", DegreesExact( rotation ) )
					.Num( "anamorphic_squeeze", squeeze ).Num( "shift_x", shift_x ).Num( "shift_y", shift_y );
				c.Commit( "camera/default" );
			}
			return true;
		}

		bool SetCameraNearClip( RISE::IJobPriv& job, const char* name, const double near_clip )
		{
			if( !job.SetCameraNearClip( name, near_clip ) ) return false;
			if( SceneTextRecorder* r = Active() ) {
				ChunkText lines( *r, "" );
				lines.Num( "near_clip", near_clip );
				if( !r->Amend( "camera/default", lines.Lines() ) ) {
					r->Fail( "export: the camera near clip has no recorded camera chunk" );
				}
			}
			return true;
		}

		// ---- lights ---------------------------------------------------------

		bool AddPointOmniLight( RISE::IJobPriv& job, const char* name, const double power, const double color[3],
			const char* cs, const double position[3], const bool shoot )
		{
			if( !job.AddPointOmniLight( name, power, color, cs, position, shoot ) ) return false;
			if( SceneTextRecorder* r = Active() ) {
				ChunkText c( *r, "omni_light" );
				c.Name( "name", name ).Num( "power", power ).Vec( "color", color, 3 ).Str( "colorspace", cs )
					.Vec( "position", position, 3 ).Bool( "shootphotons", shoot );
				c.Commit();
			}
			return true;
		}

		bool AddPointSpotLight( RISE::IJobPriv& job, const char* name, const double power, const double color[3],
			const char* cs, const double focus[3], const double inner, const double outer, const double position[3], const bool shoot )
		{
			if( !job.AddPointSpotLight( name, power, color, cs, focus, inner, outer, position, shoot ) ) return false;
			if( SceneTextRecorder* r = Active() ) {
				ChunkText c( *r, "spot_light" );
				c.Name( "name", name ).Num( "power", power ).Vec( "color", color, 3 ).Str( "colorspace", cs )
					.Vec( "position", position, 3 ).Vec( "target", focus, 3 )
					.Str( "inner", DegreesExact( inner ) ).Str( "outer", DegreesExact( outer ) ).Bool( "shootphotons", shoot );
				c.Commit();
			}
			return true;
		}

		bool AddDirectionalLight( RISE::IJobPriv& job, const char* name, const double power, const double color[3],
			const char* cs, const double direction[3] )
		{
			if( !job.AddDirectionalLight( name, power, color, cs, direction ) ) return false;
			if( SceneTextRecorder* r = Active() ) {
				ChunkText c( *r, "directional_light" );
				c.Name( "name", name ).Num( "power", power ).Vec( "color", color, 3 ).Str( "colorspace", cs ).Vec( "direction", direction, 3 );
				c.Commit();
			}
			return true;
		}

		bool AddAmbientLight( RISE::IJobPriv& job, const char* name, const double power, const double color[3], const char* cs )
		{
			if( !job.AddAmbientLight( name, power, color, cs ) ) return false;
			if( SceneTextRecorder* r = Active() ) {
				ChunkText c( *r, "ambient_light" );
				c.Name( "name", name ).Num( "power", power ).Vec( "color", color, 3 ).Str( "colorspace", cs );
				c.Commit();
			}
			return true;
		}

		// ---- geometry and objects -------------------------------------------

		bool AddBoxGeometry( RISE::IJobPriv& job, const char* name, const double w, const double h, const double d )
		{
			if( !job.AddBoxGeometry( name, w, h, d ) ) return false;
			if( SceneTextRecorder* r = Active() ) {
				ChunkText c( *r, "box_geometry" );
				c.Name( "name", name ).Num( "width", w ).Num( "height", h ).Num( "depth", d );
				c.Commit();
			}
			return true;
		}

		//! Write a built indexed mesh as a .risemesh (TriangleMeshGeometry-
		//! Indexed::Serialize: positions, normals, UVs, per-corner indices,
		//! face-normal and double-sided flags) and record its chunk.
		void RecordMesh( RISE::IJobPriv& job, const rise_blender_mesh& mesh )
		{
			SceneTextRecorder* r = Active();
			if( !r ) {
				return;
			}
			if( mesh.num_named_attributes > 0 ) {
				r->Warn( std::string( "Mesh '" ) + mesh.name + "': named per-corner attributes (Attribute / Color Attribute nodes) "
					"have no .RISEscene carrier and are not exported; materials reading them see their defaults." );
			}
			if( mesh.num_tangents > 0 && mesh.tangent_is_shader_direction ) {
				r->Warn( std::string( "Mesh '" ) + mesh.name + "': per-corner shader directions (a linked Tangent) have no "
					".RISEscene carrier and are not exported; anisotropy uses the default tangent frame." );
			} else if( mesh.num_tangents > 0 ) {
				r->Warn( std::string( "Mesh '" ) + mesh.name + "': UV tangents are not exported; the scene rebuilds the default tangent frame." );
			}
			RISE::IGeometryManager* gmgr = job.GetGeometries();
			RISE::ITriangleMeshGeometryIndexed* geometry = gmgr ?
				dynamic_cast<RISE::ITriangleMeshGeometryIndexed*>( gmgr->GetItem( mesh.name ) ) : 0;
			if( !geometry ) {
				r->Fail( std::string( "export: mesh '" ) + mesh.name + "' is not an indexed triangle mesh" );
				return;
			}
			std::string finalPath;
			const std::filesystem::path file = r->NewAssetPath( mesh.name, ".risemesh", finalPath );
			if( file.empty() ) {
				return;
			}
			RISE::Implementation::DiskFileWriteBuffer* out = new RISE::Implementation::DiskFileWriteBuffer( file.u8string().c_str() );
			bool saved = false;
			if( out->ReadyToWrite() ) {
				geometry->Serialize( *out );
				saved = out->Finish( true );
			}
			out->release();
			if( !saved ) {
				r->Fail( "export: cannot write the mesh file '" + file.u8string() + "'" );
				return;
			}
			ChunkText c( *r, "risemesh_geometry" );
			c.Name( "name", mesh.name ).Str( "file", finalPath ).Bool( "face_normals", mesh.use_face_normals != 0 );
			c.Commit();
		}

		std::string ObjectKey( const char* name ) { return std::string( "object/" ) + ( name ? name : "" ); }

		//! Recorded only after the groom's object was placed (and recorded),
		//! just before that object's chunk: a groom that fails, or whose
		//! object is left out of the export (hidden), leaves no orphan
		//! chunk and copies no .hair file.
		void RecordHairGeometry( const char* name, const char* file, const double width_root, const double width_tip,
			const char* objectName )
		{
			if( SceneTextRecorder* r = Active() ) {
				ChunkText c( *r, "hair_geometry" );
				c.Name( "name", name ).File( "file", file ).Num( "width_root", width_root ).Num( "width_tip", width_tip );
				c.CommitBefore( ObjectKey( objectName ) );
			}
		}

		//! An object placed by a full matrix (rise_blender_object.transform,
		//! row-major).  The `matrix` param lists Blender's matrix column by
		//! column (Job::AddObjectMatrix reads m[4i+j] into _ij, where
		//! blender_matrix_to_rise_matrix puts transform[4j+i]).
		void RecordObject( const rise_blender_object& object, const char* shaderName )
		{
			SceneTextRecorder* r = Active();
			if( !r ) {
				return;
			}
			if( object.visible == 0 ) {
				r->Warn( std::string( "Object '" ) + object.name + "' is hidden from rays in the render; the scene language "
					"cannot hide an object, so it is left out of the export." );
				return;
			}
			double m[16];
			for( int row = 0; row < 4; ++row ) {
				for( int col = 0; col < 4; ++col ) {
					m[4 * col + row] = double( object.transform[4 * row + col] );
				}
			}
			ChunkText c( *r, "standard_object" );
			c.Name( "name", object.name ).Ref( "geometry", object.geometry_name ).Ref( "material", object.material_name )
				.Ref( "modifier", object.modifier_name ).Ref( "shader", shaderName ).Vec( "matrix", m, 16 )
				.Bool( "casts_shadows", object.casts_shadows != 0 ).Bool( "receives_shadows", object.receives_shadows != 0 );
			const double color[4] = { object.object_color[0], object.object_color[1], object.object_color[2], object.object_color[3] };
			c.Vec( "object_color", color, 4 ).Num( "object_index", object.object_index )
				.Num( "object_random", object.object_random ).Num( "particle_random", object.particle_random );
			c.Commit( ObjectKey( object.name ) );
		}

		//! The volume boundary box an imported VDB medium lives in.
		void RecordPositionedObject( const char* name, const char* geometry, const char* material, const double position[3],
			const bool casts_shadows )
		{
			SceneTextRecorder* r = Active();
			if( !r ) {
				return;
			}
			ChunkText c( *r, "standard_object" );
			c.Name( "name", name ).Ref( "geometry", geometry ).Ref( "material", material ).Vec( "position", position, 3 )
				.Bool( "casts_shadows", casts_shadows );
			c.Commit( ObjectKey( name ) );
		}

		void RecordInteriorMedium( const char* object, const char* medium )
		{
			if( SceneTextRecorder* r = Active() ) {
				ChunkText lines( *r, "" );
				lines.Raw( "interior_medium", r->RefOf( medium, RISE::ChunkCategory::Medium ) );
				if( !r->Amend( ObjectKey( object ), lines.Lines() ) ) {
					r->Warn( std::string( "The interior medium of '" ) + object + "' is not exported (its object is not in the scene)." );
				}
			}
		}

		// ---- media ----------------------------------------------------------

		std::string PhaseText( const rise_blender_medium& medium )
		{
			if( medium.phase_type == RISE_BLENDER_PHASE_HG ) {
				return "hg " + ChunkText::Format( clamp_value<double>( medium.phase_g, -0.99, 0.99 ) );
			}
			return "isotropic";
		}

		void RecordHomogeneousMedium( const rise_blender_medium& medium )
		{
			SceneTextRecorder* r = Active();
			if( !r ) {
				return;
			}
			if( color_non_zero( medium.emission ) ) {
				r->Warn( std::string( "Medium '" ) + medium.name + "': homogeneous_medium has no emission; the volume's "
					"emission is not exported." );
			}
			const double a[3] = { medium.sigma_a[0], medium.sigma_a[1], medium.sigma_a[2] };
			const double sc[3] = { medium.sigma_s[0], medium.sigma_s[1], medium.sigma_s[2] };
			ChunkText c( *r, "homogeneous_medium" );
			c.Name( "name", medium.name ).Vec( "absorption", a, 3 ).Vec( "scattering", sc, 3 ).Str( "phase", PhaseText( medium ) );
			c.Commit();
		}

#ifdef RISE_BLENDER_ENABLE_OPENVDB
		//! The slice stack lives in a temporary cache the render deletes, so
		//! the export copies it into the assets folder first.
		void RecordHeterogeneousMedium( const rise_blender_medium& medium, const SliceStackInfo& stack,
			const double sigma_a[3], const double sigma_s[3], const double emission[3] )
		{
			SceneTextRecorder* r = Active();
			if( !r ) {
				return;
			}
			std::string finalDir;
			const std::filesystem::path dir = r->NewAssetPath( std::string( medium.name ) + "_slices", "", finalDir );
			if( dir.empty() ) {
				return;
			}
			std::error_code ec;
			std::filesystem::create_directories( dir, ec );
			if( ec ) {
				r->Fail( "export: cannot create the volume slice folder '" + dir.u8string() + "'" );
				return;
			}
			// Both patterns are printf formats: escape the directory part.
			const std::string src_pattern = stack.file_pattern;
			const std::string dst_pattern = escape_printf_percent( dir.u8string() ) + "/slice_%04d.raw";
			const std::string scene_pattern = escape_printf_percent( finalDir ) + "/slice_%04d.raw";
			for( unsigned int z = stack.start_z; z <= stack.end_z; ++z ) {
				char src[4096], dst[4096];
				const int src_len = std::snprintf( src, sizeof( src ), src_pattern.c_str(), z );
				const int dst_len = std::snprintf( dst, sizeof( dst ), dst_pattern.c_str(), z );
				if( src_len < 0 || size_t( src_len ) >= sizeof( src ) || dst_len < 0 || size_t( dst_len ) >= sizeof( dst ) ) {
					r->Fail( "export: a volume slice path is too long to copy" );
					return;
				}
				// The source slice was written (and is read by the library's
				// heterogeneous medium) through the NARROW path, so it is opened
				// the same way; the destination is this export's own UTF-8 path.
				std::filesystem::copy_file( std::filesystem::path( src ), std::filesystem::u8path( dst ),
					std::filesystem::copy_options::overwrite_existing, ec );
				if( ec ) {
					r->Fail( std::string( "export: cannot copy volume slice '" ) + src + "': " + ec.message() );
					return;
				}
			}
			const double lo[3] = { medium.bbox_min[0], medium.bbox_min[1], medium.bbox_min[2] };
			const double hi[3] = { medium.bbox_max[0], medium.bbox_max[1], medium.bbox_max[2] };
			const double no_emission[3] = { 0.0, 0.0, 0.0 };
			ChunkText c( *r, "heterogeneous_medium" );
			c.Name( "name", medium.name ).Vec( "absorption", sigma_a, 3 ).Vec( "scattering", sigma_s, 3 )
				.Vec( "emission", color_non_zero( medium.emission ) ? emission : no_emission, 3 )
				.Str( "phase", PhaseText( medium ) ).Str( "volume_pattern", scene_pattern )
				.UInt( "volume_width", stack.width ).UInt( "volume_height", stack.height )
				.UInt( "volume_startz", stack.start_z ).UInt( "volume_endz", stack.end_z ).Str( "accessor", "t" )
				.Vec( "bbox_min", lo, 3 ).Vec( "bbox_max", hi, 3 );
			c.Commit();
		}

#endif

		void RecordGlobalMedium( const char* medium )
		{
			if( SceneTextRecorder* r = Active() ) {
				ChunkText c( *r, "global_medium" );
				c.Ref( "medium", medium );
				c.Commit();
			}
		}

		bool AddHairMaterial( RISE::IJobPriv& job, const char* name, const char* color, const char* sigma_a,
			const char* eumelanin, const char* pheomelanin, const char* beta_m, const char* beta_n,
			const char* alpha, const char* ior )
		{
			if( !job.AddHairMaterial( name, color, sigma_a, eumelanin, pheomelanin, beta_m, beta_n, alpha, ior ) ) return false;
			if( SceneTextRecorder* r = Active() ) {
				ChunkText c( *r, "hair_material" );
				c.Name( "name", name ).Ref( "color", color ).Ref( "sigma_a", sigma_a ).Ref( "eumelanin", eumelanin )
					.Ref( "pheomelanin", pheomelanin ).Ref( "beta_m", beta_m ).Ref( "beta_n", beta_n )
					.Ref( "alpha", alpha ).Ref( "ior", ior );
				c.Commit( MaterialKey( name ) );
			}
			return true;
		}
	} // namespace rec

	bool configure_camera( RISE::IJobPriv& job, const rise_blender_camera& camera, char* error_message, const size_t error_message_size )
	{
		double location[3] = { camera.location[0], camera.location[1], camera.location[2] };
		double forward[3] = { camera.forward[0], camera.forward[1], camera.forward[2] };
		double up[3] = { camera.up[0], camera.up[1], camera.up[2] };
		normalize3( forward );
		normalize3( up );

		double lookat[3] = {
			location[0] + forward[0],
			location[1] + forward[1],
			location[2] + forward[2]
		};
		double orientation[3] = { 0.0, 0.0, 0.0 };
		double target_orientation[2] = { 0.0, 0.0 };

		// Drive Scene's active Film from the Blender render-settings
		// dims BEFORE adding the camera.  Job::Add*Camera reads
		// xres/yres/pixelAR from the active Film at construction; no
		// need to thread them through the call.
		rec::SetFilm( job, camera.width, camera.height, camera.pixel_aspect );

		if( camera.projection_type == RISE_BLENDER_CAMERA_ORTHOGRAPHIC ) {
			const double square_dimension = std::max<unsigned int>( camera.width, camera.height );
			const double vp_scale[2] = {
				double( camera.ortho_scale ) * ( double( camera.width ) / square_dimension ) * 0.5,
				double( camera.ortho_scale ) * ( double( camera.height ) / square_dimension ) * 0.5
			};

			if( !rec::AddOrthographicCamera( job,
				"default",
				location,
				lookat,
				up,
				vp_scale,
				0.0,
				0.0,
				0.0,
				orientation,
				target_orientation ) )
			{
				write_error( error_message, error_message_size, "Failed to configure the orthographic camera" );
				return false;
			}

			if( camera.clip_start > 0.0f ) {
				rec::SetCameraNearClip( job, "default", double( camera.clip_start ) );
			}
			return true;
		}

		if( camera.projection_type == RISE_BLENDER_CAMERA_FISHEYE ) {
			const double clamped_fov = std::max(
				1.0e-3,
				std::min( RISE::PI, double( camera.fov_y_radians > 0.0f ? camera.fov_y_radians : float( RISE::PI ) ) ) );
			const double scale = std::max( 1.0e-4, std::min( 2.0, 2.0 * std::sin( 0.5 * clamped_fov ) ) );
			if( !rec::AddFisheyeCamera( job,
				"default",
				location,
				lookat,
				up,
				0.0,
				0.0,
				0.0,
				orientation,
				target_orientation,
				scale ) )
			{
				write_error( error_message, error_message_size, "Failed to configure the fisheye camera" );
				return false;
			}

			if( camera.clip_start > 0.0f ) {
				rec::SetCameraNearClip( job, "default", double( camera.clip_start ) );
			}
			return true;
		}

		// Realistic-camera dispatch (ABI v7 + v25):
		//   1. When Blender's DOF is enabled (`use_dof != 0`), route through
		//      AddThinlensCamera with full optical DOF + lens shift.
		//   2. ABI v25: when `use_dof == 0` but non-zero principal-point lens
		//      shift (`shift_x` / `shift_y`) is authored with valid focal/sensor
		//      dimensions, route through AddThinlensCamera with a pinhole-sized
		//      aperture (`fstop = 1e6`) so architectural / tilt-shift framing
		//      matches Cycles without introducing blur.
		//   3. Otherwise take the pinhole path bit-identically.
		const bool has_lens_shift =
			std::isfinite( camera.shift_x ) && std::isfinite( camera.shift_y ) &&
			( std::fabs( camera.shift_x ) > 1.0e-6f || std::fabs( camera.shift_y ) > 1.0e-6f ) &&
			std::isfinite( camera.focal_length_mm ) && camera.focal_length_mm > 0.0f &&
			std::isfinite( camera.sensor_width_mm ) && camera.sensor_width_mm > 0.0f &&
			std::isfinite( camera.sensor_height_mm ) && camera.sensor_height_mm > 0.0f;
		const bool use_thinlens = ( camera.use_dof != 0 ) || has_lens_shift;
		const bool pinhole_shift_mode = ( camera.use_dof == 0 ) && has_lens_shift;
		const double scene_unit_meters =
			( camera.scene_unit_meters > 0.0f )
				? double( camera.scene_unit_meters )
				: 1.0;

		if( use_thinlens ) {
			// RISE's AddThinlensCamera convention is "sensor_size is
			// the horizontal extent and the image is fit horizontally"
			// (see ThinLensCamera.cpp ~line 153).  Cycles supports
			// three fit modes; we translate each to the equivalent
			// horizontal sensor extent so RISE's renderer reproduces
			// Cycles' framing 1:1.
			//
			//   HORIZONTAL fit: pass sensor_width directly.
			//   VERTICAL   fit: pass sensor_height * display_aspect so
			//                   the image's horizontal extent ends up
			//                   = sensor_height * display_aspect and
			//                   vertical = sensor_height. ✓
			//   AUTO       fit: Blender's `BKE_camera_sensor_fit` picks
			//                   by RENDER GATE aspect (pixel-aspect-
			//                   aware), not physical sensor aspect.
			//                   The Python exporter resolves AUTO to
			//                   HORIZONTAL/VERTICAL via that rule
			//                   before sending us the answer.
			//
			// The "display aspect" used here MUST include pixel_aspect
			// because RISE's camera transform later pre-stretches X
			// by pixelAR via ComputeScaleFromAR — see ThinLensCamera
			// imageAspect derivation for the matching consumer side.
			const double image_w = ( camera.width > 0 ) ? double( camera.width ) : 1.0;
			const double image_h = ( camera.height > 0 ) ? double( camera.height ) : 1.0;
			const double pixel_ar = ( camera.pixel_aspect > 0.0f )
				? double( camera.pixel_aspect ) : 1.0;
			const double display_aspect = ( image_w * pixel_ar ) / image_h;
			const double sensor_w_mm = double( camera.sensor_width_mm );
			const double sensor_h_mm = double( camera.sensor_height_mm );
			const double sensor_size_mm =
				( camera.sensor_fit_vertical != 0 )
					? ( sensor_h_mm * display_aspect )
					: sensor_w_mm;

			// Blender / Cycles store lens shift as a fraction of the
			// FITTED sensor dimension, applied to BOTH X and Y — not
			// against separate physical sensor axes.  See Blender's
			// `view_plane_compute` (source/blender/blenkernel/intern/
			// camera.cc): `dx = sensor_size_fit * cam->shiftx; dy =
			// sensor_size_fit * cam->shifty;`  Earlier code used
			// sensor_w for shift_x and sensor_h for shift_y, which
			// under-shifted Y on horizontal fit and over-shifted X on
			// vertical fit — adversarial review round 8, P1.
			const double sensor_size_fit_mm = ( camera.sensor_fit_vertical != 0 )
				? sensor_h_mm
				: sensor_w_mm;
			const double shift_x_mm =
				double( camera.shift_x ) * sensor_size_fit_mm;
			const double shift_y_mm =
				double( camera.shift_y ) * sensor_size_fit_mm;
			const double aperture_ratio =
				( camera.aperture_ratio > 0.0f )
					? double( camera.aperture_ratio )
					: 1.0;

			const double effective_fstop = pinhole_shift_mode
				? 1.0e6
				: double( camera.fstop );
			const double focal_scene_units =
				double( camera.focal_length_mm ) * ( 0.001 / scene_unit_meters );
			const double effective_focus_distance = pinhole_shift_mode
				? std::max( 1.0e4, 1.0e6 * focal_scene_units )
				: double( camera.focus_distance );
			const unsigned int effective_blades = pinhole_shift_mode
				? 0u
				: static_cast<unsigned int>( camera.aperture_blades < 0 ? 0 : camera.aperture_blades );
			const double effective_aperture_ratio = pinhole_shift_mode
				? 1.0
				: aperture_ratio;

			if( !rec::AddThinlensCamera( job,
				"default",
				location,
				lookat,
				up,
				sensor_size_mm,
				double( camera.focal_length_mm ),
				effective_fstop,
				effective_focus_distance,
				scene_unit_meters,
				0.0,	// exposure (Cycles has no native shutter time → 0)
				0.0,	// scanningRate
				0.0,	// pixelRate
				orientation,
				target_orientation,
				effective_blades,
				pinhole_shift_mode ? 0.0 : double( camera.aperture_rotation_radians ),
				effective_aperture_ratio,
				0.0,	// tiltX — Blender's camera has no native tilt
				0.0,	// tiltY
				shift_x_mm,
				shift_y_mm,
				pinhole_shift_mode ? 0.0 : double( camera.iso ) ) )
			{
				write_error( error_message, error_message_size,
					"Failed to configure the thin-lens (DOF) camera" );
				return false;
			}

			if( camera.clip_start > 0.0f ) {
				rec::SetCameraNearClip( job, "default", double( camera.clip_start ) );
			}
			return true;
		}

		// Pinhole fallback — forward iso / fstop so the EV pipeline
		// still applies when the user wants physical exposure without
		// aperture-disc DOF.
		if( !rec::AddPinholeCamera( job,
			"default",
			location,
			lookat,
			up,
			camera.fov_y_radians,
			0.0,
			0.0,
			0.0,
			orientation,
			target_orientation,
			double( camera.iso ),
			double( camera.fstop ) ) )
		{
			write_error( error_message, error_message_size, "Failed to configure the perspective camera" );
			return false;
		}

		if( camera.clip_start > 0.0f ) {
			rec::SetCameraNearClip( job, "default", double( camera.clip_start ) );
		}
		return true;
	}

	bool add_painter(
		RISE::IJobPriv& job,
		const rise_blender_painter& painter,
		char* error_message,
		const size_t error_message_size
	)
	{
		if( !painter.name || !painter.name[0] ) {
			write_error( error_message, error_message_size, "Encountered a painter with no name" );
			return false;
		}

		double color[3] = { painter.color[0], painter.color[1], painter.color[2] };
		double scale[3] = { painter.scale[0], painter.scale[1], painter.scale[2] };
		double shift[3] = { painter.shift[0], painter.shift[1], painter.shift[2] };
		const char filter_type = static_cast<char>( painter.filter_type );
		const char color_space = texture_color_space_value( painter.color_space );
		const char wrap_mode = ( painter.wrap_mode >= 0 && painter.wrap_mode <= 2 )
			? static_cast<char>( painter.wrap_mode )
			: static_cast<char>( 0 );

		switch( painter.kind )
		{
		case RISE_BLENDER_PAINTER_UNIFORM:
			if( !rec::AddUniformColorPainter( job, painter.name, color, uniform_color_space_name( painter.color_space ) ) ) {
				write_error( error_message, error_message_size, "Failed to create a uniform painter" );
				return false;
			}
			return true;

		case RISE_BLENDER_PAINTER_TEXTURE_PNG:
			if( !painter.path || !rec::AddPNGTexturePainter( job, painter.name, painter.path, color_space, filter_type, painter.lowmemory != 0, scale, shift, wrap_mode, wrap_mode ) ) {
				write_error( error_message, error_message_size, "Failed to create a PNG texture painter" );
				return false;
			}
			return true;

		case RISE_BLENDER_PAINTER_TEXTURE_EXR:
#ifdef NO_EXR_SUPPORT
			write_error( error_message, error_message_size, "This build of RISE does not include EXR texture support" );
			return false;
#else
			if( !painter.path || !rec::AddEXRTexturePainter( job, painter.name, painter.path, color_space, filter_type, painter.lowmemory != 0, scale, shift, wrap_mode, wrap_mode ) ) {
				write_error( error_message, error_message_size, "Failed to create an EXR texture painter" );
				return false;
			}
			return true;
#endif

		case RISE_BLENDER_PAINTER_TEXTURE_HDR:
			if( !painter.path || !rec::AddHDRTexturePainter( job, painter.name, painter.path, filter_type, painter.lowmemory != 0, scale, shift, wrap_mode, wrap_mode ) ) {
				write_error( error_message, error_message_size, "Failed to create an HDR texture painter" );
				return false;
			}
			return true;

		case RISE_BLENDER_PAINTER_TEXTURE_TIFF:
#ifdef NO_TIFF_SUPPORT
			write_error( error_message, error_message_size, "This build of RISE does not include TIFF texture support" );
			return false;
#else
			if( !painter.path || !rec::AddTIFFTexturePainter( job, painter.name, painter.path, color_space, filter_type, painter.lowmemory != 0, scale, shift, wrap_mode, wrap_mode ) ) {
				write_error( error_message, error_message_size, "Failed to create a TIFF texture painter" );
				return false;
			}
			return true;
#endif

		case RISE_BLENDER_PAINTER_BLEND:
			if( !painter.painter_a_name || !painter.painter_b_name || !painter.mask_painter_name ||
				!rec::AddBlendPainter( job, painter.name, painter.painter_a_name, painter.painter_b_name, painter.mask_painter_name ) )
			{
				write_error( error_message, error_message_size, "Failed to create a blend painter" );
				return false;
			}
			return true;

		case RISE_BLENDER_PAINTER_TEXTURE_JPEG:
			if( !painter.path || !rec::AddJPEGTexturePainter( job, painter.name, painter.path, color_space, filter_type, painter.lowmemory != 0, scale, shift, wrap_mode, wrap_mode ) ) {
				write_error( error_message, error_message_size, "Failed to create a JPEG texture painter" );
				return false;
			}
			return true;

		case RISE_BLENDER_PAINTER_UV_TRANSFORM:
			// Wraps a source painter (named by `painter_a_name`) in a
			// UV-space affine transform.  Used for Blender Mapping
			// nodes (vector_type=POINT) between a Texture Coordinate
			// and an Image Texture node; the {offset_u, offset_v,
			// rotation, scale_u, scale_v} tuple comes from the
			// Mapping node's Location.xy / Rotation.z / Scale.xy.
			if( !painter.painter_a_name ||
				!rec::AddUVTransformPainter( job,
					painter.name,
					painter.painter_a_name,
					painter.uv_offset_u,
					painter.uv_offset_v,
					painter.uv_rotation,
					painter.uv_scale_u,
					painter.uv_scale_v ) )
			{
				write_error( error_message, error_message_size, "Failed to create a UV transform painter" );
				return false;
			}
			return true;

		case RISE_BLENDER_PAINTER_EXPRESSION:
			{
				if( !painter.expression || !painter.expression[0] ) {
					write_error( error_message, error_message_size, "Encountered an empty expression painter" );
					return false;
				}
				std::vector<std::string> def_storage;
				std::string final_expr;
				const std::string raw( painter.expression );
				std::size_t pos = 0;
				while( pos <= raw.size() ) {
					const std::size_t nl = raw.find( '\n', pos );
					std::string line = ( nl == std::string::npos )
						? raw.substr( pos )
						: raw.substr( pos, nl - pos );
					if( !line.empty() && line.back() == '\r' ) {
						line.pop_back();
					}
					const std::size_t first = line.find_first_not_of( " \t" );
					if( first != std::string::npos ) {
						const std::string trimmed = line.substr( first );
						if( trimmed.size() > 4 && trimmed.compare( 0, 4, "def " ) == 0 ) {
							def_storage.push_back( trimmed.substr( 4 ) );
						} else if( !final_expr.empty() ) {
							write_error( error_message, error_message_size, "Expression painter contains multiple root expression lines" );
							return false;
						} else {
							final_expr = trimmed;
						}
					}
					if( nl == std::string::npos ) break;
					pos = nl + 1;
				}
				std::vector<const char*> def_ptrs;
				def_ptrs.reserve( def_storage.size() );
				for( const std::string& d : def_storage ) {
					def_ptrs.push_back( d.c_str() );
				}
				std::string compile_diag;
				struct DiagSinkGuard {
					std::string* prev;
					explicit DiagSinkGuard( std::string& dst ) : prev( RISE::g_cstFinalizeDiagSink ) {
						RISE::g_cstFinalizeDiagSink = &dst;
					}
					~DiagSinkGuard() { RISE::g_cstFinalizeDiagSink = prev; }
				} diag_guard( compile_diag );
				const bool ok = !final_expr.empty() &&
					rec::AddExpressionPainter(
						job,
						painter.name,
						final_expr.c_str(),
						def_ptrs.empty() ? nullptr : def_ptrs.data(),
						static_cast<unsigned int>( def_ptrs.size() ) );
				if( !ok ) {
					std::string msg = "Failed to create an expression painter";
					if( !compile_diag.empty() ) {
						msg += ": " + compile_diag;
					}
					write_error( error_message, error_message_size, msg.c_str() );
					return false;
				}
				return true;
			}
		}

		write_error( error_message, error_message_size, "Encountered an unsupported painter type" );
		return false;
	}

	bool add_modifier(
		RISE::IJobPriv& job,
		const rise_blender_modifier& modifier,
		char* error_message,
		const size_t error_message_size
	)
	{
		if( !modifier.name || !modifier.name[0] ) {
			write_error( error_message, error_message_size, "Encountered an invalid modifier payload" );
			return false;
		}
		if( modifier.kind != RISE_BLENDER_MODIFIER_STACK &&
			modifier.kind != RISE_BLENDER_MODIFIER_BLEND &&
			!modifier.source_painter_name )
		{
			write_error( error_message, error_message_size, "Encountered an invalid modifier payload" );
			return false;
		}

		switch( modifier.kind )
		{
		case RISE_BLENDER_MODIFIER_BUMP:
			{
				// `IJob::AddBumpMapModifier`'s SIGNATURE is ABI-frozen (it has no
				// `normalize` parameter) and always builds the legacy
				// window-COUPLED fold (RISE_API_CreateBumpMapModifier ==
				// ...Ex(..., normalizeGradient=false)) -- see Job.cpp /
				// RISE_API.cpp.  That fold made the exporter's Bump-node
				// amplitude ~200x weaker once `_build_bump_modifier` shrank its
				// half-step `window` from 1.0 (the whole UV range -- a bug) to
				// 0.005 (a texel-scale finite-difference step), because the
				// delivered tilt is `scale*2*window*grad`.  Bypass the ABI-frozen
				// shim here and reach `RISE_API_CreateBumpMapModifierEx` directly
				// with normalizeGradient=modifier.normalize, resolving/registering
				// through IJobPriv exactly the way the old registry-parser
				// `normalize_gradient TRUE` path did -- the same
				// resolve-via-manager / Ex-create / AddItem-then-release shape
				// used elsewhere in this file (e.g. the hair scalar-painter
				// wrapper above).
				RISE::IFunction2D* pFunc = job.GetFunction2Ds()->GetItem( modifier.source_painter_name );
				if( !pFunc ) {
					write_error( error_message, error_message_size, "Failed to create a bump modifier: source painter/function not found" );
					return false;
				}

				RISE::IRayIntersectionModifier* pModifier = 0;
				RISE::RISE_API_CreateBumpMapModifierEx(
					&pModifier, *pFunc, modifier.scale, modifier.window, modifier.normalize != 0 );
				if( !pModifier ) {
					write_error( error_message, error_message_size, "Failed to create a bump modifier" );
					return false;
				}

				const bool added = job.GetModifiers()->AddItem( pModifier, modifier.name );
				pModifier->release();
				if( !added ) {
					write_error( error_message, error_message_size, "Failed to create a bump modifier" );
					return false;
				}
				// RISE_API_CreateBumpMapModifierEx is a uv-domain ReliefModifier
				// over a Function2DScalarPainter of the source with the
				// amplitude folded in (RISE_API.cpp): its scene form is a
				// `function2d` scalar_painter and a `relief_modifier domain uv`.
				if( rec::Active() ) {
					const double scale = modifier.scale;
					const double window = modifier.window;
					const double folded = window > 0.0 ? ( modifier.normalize != 0 ? -scale : -scale * 2.0 * window ) : 0.0;
					const std::string heightName = std::string( modifier.name ) + "::bumpheight";
					rec::RecordFunction2DScalar( heightName, modifier.source_painter_name );
					rec::RecordReliefModifier( modifier.name, heightName.c_str(), folded, "uv", window );
				}
			}
			return true;

		case RISE_BLENDER_MODIFIER_NORMAL_MAP:
			// AddNormalMapModifier(name, painter, scale) — glTF
			// normalTexture.scale.  The painter must have been
			// registered with Rec709RGB_Linear (RISE_BLENDER_COLOR_LINEAR)
			// colour space so the encoded surface tangent stays bit-exact.
			if( !rec::AddNormalMapModifier( job, modifier.name, modifier.source_painter_name, modifier.scale ) ) {
				write_error( error_message, error_message_size, "Failed to create a normal-map modifier" );
				return false;
			}
			return true;

		case RISE_BLENDER_MODIFIER_RELIEF:
			{
				// ABI v20 — 3D surface-domain ReliefModifier for procedural
				// ShaderNodeBump height expressions.  Resolve the source
				// colour painter and wrap channel R in an IScalarPainter
				// (reusing the wrapper when multiple modifiers reference the
				// same height painter), then delegate to AddReliefModifier
				// in "surface" domain.
				RISE::IPainterManager* pmgr = job.GetPainters();
				RISE::IScalarPainterManager* smgr = job.GetScalarPainters();
				if( !pmgr || !smgr ) {
					write_error( error_message, error_message_size, "Failed to create a relief modifier: painter managers unavailable" );
					return false;
				}

				std::string heightName;
				if( !modifier.source_painter_name || !modifier.source_painter_name[0] ||
					std::strcmp( modifier.source_painter_name, "none" ) == 0 )
				{
					write_error( error_message, error_message_size, "Failed to create a relief modifier: source painter is empty or 'none'" );
					return false;
				}
				RISE::IPainter* pColorPainter = pmgr->GetItem( modifier.source_painter_name );
				if( pColorPainter ) {
					heightName = std::string( modifier.source_painter_name ) + "::reliefheight";
					if( !smgr->GetItem( heightName.c_str() ) ) {
						RISE::IScalarPainter* pScalar = 0;
						RISE::RISE_API_CreatePainterChannelScalarPainter(
							&pScalar, *pColorPainter, 0, RISE::Scalar( 1.0 ), RISE::Scalar( 0.0 ) );
						if( !pScalar ) {
							write_error( error_message, error_message_size, "Failed to create scalar height wrapper for relief modifier" );
							return false;
						}
						const bool added = smgr->AddItem( pScalar, heightName.c_str() );
						pScalar->release();
						if( !added ) {
							write_error( error_message, error_message_size, "Failed to register scalar height wrapper for relief modifier" );
							return false;
						}
						rec::RecordChannelScalar( heightName, modifier.source_painter_name, 0, 1.0, 0.0 );
					}
				} else if( smgr->GetItem( modifier.source_painter_name ) ) {
					heightName = modifier.source_painter_name;
				} else {
					write_error( error_message, error_message_size, "Failed to create a relief modifier: source painter not found" );
					return false;
				}

				if( !rec::AddReliefModifier( job, modifier.name, heightName.c_str(), double( modifier.scale ), "surface", double( modifier.window ) ) ) {
					write_error( error_message, error_message_size, "Failed to create a relief modifier" );
					return false;
				}
			}
			return true;

		case RISE_BLENDER_MODIFIER_STACK:
			{
				if( !modifier.stack_member_names || modifier.num_stack_members == 0 ) {
					write_error( error_message, error_message_size, "Failed to create a modifier stack: empty member list" );
					return false;
				}
				std::vector<const char*> members;
				members.reserve( modifier.num_stack_members );
				for( uint32_t i = 0; i < modifier.num_stack_members; ++i ) {
					const char* m = modifier.stack_member_names[i];
					if( !m || !m[0] ) {
						write_error( error_message, error_message_size, "Failed to create a modifier stack: null/empty member name" );
						return false;
					}
					members.push_back( m );
				}
				if( !rec::AddModifierStack( job, modifier.name, members.data(), static_cast<unsigned int>( members.size() ) ) ) {
					write_error( error_message, error_message_size, "Failed to create a modifier stack" );
					return false;
				}
			}
			return true;

		case RISE_BLENDER_MODIFIER_BLEND:
			{
				const char* modA = ( modifier.blend_a_name && modifier.blend_a_name[0] ) ? modifier.blend_a_name : "none";
				const char* modB = ( modifier.blend_b_name && modifier.blend_b_name[0] ) ? modifier.blend_b_name : "none";
				const char* rawW = ( modifier.blend_weight_painter_name && modifier.blend_weight_painter_name[0] )
					? modifier.blend_weight_painter_name : "0.5";
				if( std::strcmp( rawW, "none" ) == 0 ) {
					write_error( error_message, error_message_size, "Failed to create a blended modifier: weight cannot be 'none'" );
					return false;
				}
				std::string weightSpec = rawW;
				RISE::IPainterManager* pmgr = job.GetPainters();
				RISE::IScalarPainterManager* smgr = job.GetScalarPainters();
				if( pmgr && smgr && !smgr->GetItem( rawW ) ) {
					if( RISE::IPainter* pColorW = pmgr->GetItem( rawW ) ) {
						weightSpec = std::string( rawW ) + "::blendw";
						if( !smgr->GetItem( weightSpec.c_str() ) ) {
							RISE::IScalarPainter* pScalar = 0;
							RISE::RISE_API_CreatePainterChannelScalarPainter(
								&pScalar, *pColorW, 0, RISE::Scalar( 1.0 ), RISE::Scalar( 0.0 ) );
							if( !pScalar ) {
								write_error( error_message, error_message_size, "Failed to create scalar weight wrapper for blended modifier" );
								return false;
							}
							const bool added = smgr->AddItem( pScalar, weightSpec.c_str() );
							pScalar->release();
							if( !added ) {
								write_error( error_message, error_message_size, "Failed to register scalar weight wrapper for blended modifier" );
								return false;
							}
							rec::RecordChannelScalar( weightSpec, rawW, 0, 1.0, 0.0 );
						}
					}
				}
				if( !rec::AddBlendedModifier( job, modifier.name, modA, modB, weightSpec.c_str() ) ) {
					write_error( error_message, error_message_size, "Failed to create a blended modifier" );
					return false;
				}
			}
			return true;
		}

		write_error( error_message, error_message_size, "Encountered an unsupported modifier type" );
		return false;
	}

	//! ABI v18.  Registers a wavelength-varying IOR for Blender 5.3 /
	//! OpenPBR transmission dispersion: Cauchy's n(lambda) = A + B /
	//! lambda^2 with n(587.6 nm) = n_d and Abbe number
	//! (n_d - 1) / (n(486.1) - n(656.3)) = abbe.  Sampled every 1 nm over
	//! 300-900 nm into a piecewise-linear scalar painter, so spectral
	//! rasterizers see true dispersion and RGB rasterizers the per-channel
	//! IOR at ScalarPainterRGB::kChannelNM (DL-82).  Linear interpolation
	//! error is h^2/8 * max|n''| = 0.75 B / lambda^4 at h = 1 nm: 2.4e-6 in
	//! n at 300 nm for n_d = 1.5, abbe = 10 (BlenderBridgeThinFilm-
	//! DispersionTest pins the bound at abbe 8).  Refuses a curve that
	//! drops to or below zero inside the sampled band (an extreme abbe /
	//! n_d < 1).  Returns the painter name, or an empty string on failure.
	std::string register_cauchy_ior_painter(
		RISE::IJobPriv& job,
		const std::string& materialName,
		const double n_d,
		const double abbe,
		std::string& why
	)
	{
		RISE::IScalarPainterManager* smgr = job.GetScalarPainters();
		if( !smgr || !( n_d > 0.0 ) || !( abbe > 0.0 ) ) {
			why = "needs a positive IOR and Abbe number";
			return std::string();
		}

		const double lambdaF = 486.1, lambdaD = 587.6, lambdaC = 656.3;
		const double invF = 1.0 / ( lambdaF * lambdaF );
		const double invC = 1.0 / ( lambdaC * lambdaC );
		const double invD = 1.0 / ( lambdaD * lambdaD );
		const double B = ( n_d - 1.0 ) / ( abbe * ( invF - invC ) );
		const double A = n_d - B * invD;

		std::vector<std::pair<RISE::Scalar, RISE::Scalar>> samples;
		samples.reserve( 601 );
		for( int nm = 300; nm <= 900; ++nm ) {
			const double lambda = double( nm );
			const double n = A + B / ( lambda * lambda );
			if( !( n > 0.0 ) || !std::isfinite( n ) ) {
				why = "the Cauchy curve must stay positive over 300-900 nm";
				return std::string();
			}
			samples.emplace_back( RISE::Scalar( lambda ), RISE::Scalar( n ) );
		}

		const std::string name = materialName + "::ior_cauchy";
		if( smgr->GetItem( name.c_str() ) ) {
			why = "a scalar painter named '" + name + "' already exists";
			return std::string();
		}
		RISE::IScalarPainter* painter = 0;
		RISE::RISE_API_CreatePiecewiseLinearScalarPainter( &painter, samples );
		if( !painter ) {
			why = "the piecewise-linear painter could not be created";
			return std::string();
		}
		const bool added = smgr->AddItem( painter, name.c_str() );
		painter->release();
		if( !added ) {
			why = "the painter could not be registered";
			return std::string();
		}
		rec::RecordPiecewiseScalar( name, samples );
		return name;
	}

	//! Parses a whole-string numeric literal (the exporter's inline
	//! scalar format); false on trailing garbage or non-finite values.
	bool parse_scalar_literal( const char* text, double& out )
	{
		if( !text || !text[0] ) {
			return false;
		}
		char* end = 0;
		const double value = std::strtod( text, &end );
		if( end == text ) {
			return false;
		}
		while( *end && ascii_space( static_cast<unsigned char>( *end ) ) ) {
			++end;
		}
		if( *end || !std::isfinite( value ) ) {
			return false;
		}
		out = value;
		return true;
	}

	//! Forward declaration -- defined below, near its hair-path sibling
	//! `resolve_hair_scalar_slot` (ABI v12 / DL-18).
	std::string resolve_material_scalar_slot(
		RISE::IJobPriv& job,
		const char* painterName,
		const std::string& fallbackLiteral,
		const bool square = false
	);

	bool create_surface_material(
		RISE::IJobPriv& job,
		const rise_blender_material& material,
		const char* material_name,
		char* error_message,
		const size_t error_message_size
	)
	{
		switch( material.model )
		{
		case RISE_BLENDER_MATERIAL_LAMBERT:
			if( material.diffuse_painter_name && rec::AddLambertianMaterial( job, material_name, material.diffuse_painter_name ) ) {
				return true;
			}
			write_error( error_message, error_message_size, "Failed to create a Lambertian material" );
			return false;

		case RISE_BLENDER_MATERIAL_GGX:
			if( material.diffuse_painter_name && material.specular_painter_name && material.alpha_x_painter_name &&
				material.alpha_y_painter_name && material.ior_painter_name && material.extinction_painter_name &&
				rec::AddGGXMaterial( job,
					material_name,
					material.diffuse_painter_name,
					material.specular_painter_name,
					material.alpha_x_painter_name,
					material.alpha_y_painter_name,
					material.ior_painter_name,
					material.extinction_painter_name ) )
			{
				return true;
			}
			write_error( error_message, error_message_size, "Failed to create a GGX material" );
			return false;

		case RISE_BLENDER_MATERIAL_DIELECTRIC:
		{
			if( !material.tau_painter_name || !material.tau_painter_name[0] ||
				std::strcmp( material.tau_painter_name, "none" ) == 0 ||
				!material.ior_painter_name || !material.scatter_painter_name )
			{
				write_error( error_message, error_message_size, "Failed to create a dielectric material" );
				return false;
			}

			// ABI v21: if `tau_painter_name` names a registered colour IPainter
			// (e.g. a procedural expression or image texture driving glass/water
			// Base Color), wrap it into an RGB IScalarPainter via
			// `PainterRGBScalarPainter` so dielectric transmission varies
			// spatially across the surface.  Inline `"r g b"` literals and
			// pre-registered IScalarPainters pass straight through unchanged.
			std::string tauName = material.tau_painter_name;
			{
				RISE::IScalarPainterManager* smgr = job.GetScalarPainters();
				RISE::IPainterManager* pmgr = job.GetPainters();
				if( smgr && pmgr && !smgr->GetItem( material.tau_painter_name ) ) {
					RISE::IPainter* pTauColor = pmgr->GetItem( material.tau_painter_name );
					if( pTauColor ) {
						const std::string rgbWrapperName = std::string( material.tau_painter_name ) + "::tau_rgb";
						if( !smgr->GetItem( rgbWrapperName.c_str() ) ) {
							RISE::IScalarPainter* pRgbScalar = 0;
							RISE::RISE_API_CreatePainterRGBScalarPainter(
								&pRgbScalar, *pTauColor, RISE::Scalar( 1.0 ), RISE::Scalar( 0.0 ) );
							if( !pRgbScalar ) {
								write_error( error_message, error_message_size,
									"Failed to create RGB scalar wrapper for dielectric tau painter" );
								return false;
							}
							const bool added = smgr->AddItem( pRgbScalar, rgbWrapperName.c_str() );
							pRgbScalar->release();
							if( !added ) {
								write_error( error_message, error_message_size,
									"Failed to register RGB scalar wrapper for dielectric tau painter" );
								return false;
							}
							rec::RecordRGBScalar( rgbWrapperName, material.tau_painter_name, 1.0, 0.0 );
						}
						tauName = rgbWrapperName;
					}
				}
			}

			// ABI v18: transmission dispersion turns the numeric IOR into
			// a Cauchy curve pinned at the d line.
			std::string iorName = material.ior_painter_name;
			if( material.dispersion_abbe > 0.0 ) {
				double n_d = 0.0;
				if( !parse_scalar_literal( material.ior_painter_name, n_d ) || !( n_d > 0.0 ) ) {
					write_error( error_message, error_message_size,
						"Dielectric dispersion needs a single numeric IOR literal" );
					return false;
				}
				std::string why;
				iorName = register_cauchy_ior_painter( job, material_name, n_d, material.dispersion_abbe, why );
				if( iorName.empty() ) {
					const std::string message = "Failed to create the dispersive (Cauchy) IOR painter: " + why;
					write_error( error_message, error_message_size, message.c_str() );
					return false;
				}
			}

			// ABI v18: a Principled thin film on glass is a single
			// transparent AR-coating layer on the dielectric interface.
			bool ok = false;
			if( material.thin_film_thickness > 0.0 ) {
				const RISE::Scalar arN[1] = { RISE::Scalar( material.thin_film_ior > 0.0 ? material.thin_film_ior : 1.33 ) };
				const RISE::Scalar arK[1] = { RISE::Scalar( 0.0 ) };
				const RISE::Scalar arT[1] = { RISE::Scalar( material.thin_film_thickness ) };
				ok = rec::AddDielectricMaterial( job,
					material_name, tauName.c_str(), iorName.c_str(),
					material.scatter_painter_name, false, arN, arK, arT, 1u );
			} else {
				ok = rec::AddDielectricMaterial( job,
					material_name, tauName.c_str(), iorName.c_str(),
					material.scatter_painter_name, false );
			}
			if( ok ) {
				return true;
			}
			write_error( error_message, error_message_size, "Failed to create a dielectric material" );
			return false;
		}

		case RISE_BLENDER_MATERIAL_ROUGH_DIELECTRIC:
		{
			if( !material.ior_painter_name || !material.ior_painter_name[0] ||
				!material.alpha_x_painter_name || !material.alpha_x_painter_name[0] ||
				!material.alpha_y_painter_name || !material.alpha_y_painter_name[0] )
			{
				write_error( error_message, error_message_size,
					"Rough dielectric material requires ior, alpha_x, and alpha_y" );
				return false;
			}

			std::string iorName = material.ior_painter_name;
			if( material.dispersion_abbe > 0.0 ) {
				double n_d = 0.0;
				if( !parse_scalar_literal( material.ior_painter_name, n_d ) || !( n_d > 0.0 ) ) {
					write_error( error_message, error_message_size,
						"Rough dielectric dispersion needs a single numeric IOR literal" );
					return false;
				}
				std::string why;
				iorName = register_cauchy_ior_painter( job, material_name, n_d, material.dispersion_abbe, why );
				if( iorName.empty() ) {
					const std::string message = "Failed to create the dispersive (Cauchy) IOR painter: " + why;
					write_error( error_message, error_message_size, message.c_str() );
					return false;
				}
			} else {
				double n_d = 0.0;
				if( parse_scalar_literal( material.ior_painter_name, n_d ) && !( n_d > 0.0 ) ) {
					write_error( error_message, error_message_size,
						"Rough dielectric IOR literal must be finite and > 0" );
					return false;
				}
			}

			// Resolve an alpha_x / alpha_y slot:
			//  - If it names a registered colour IPainter (Blender perceptual
			//    roughness [0, 1]), wrap channel R in a clamped, squared channel view
			//    so every texel/expression (even out-of-range or NaN) clamps to [0, 1]
			//    and maps via (0.01 + 0.99*r)^2 into [1e-4, 1.0].
			//  - Otherwise pass inline GGX alpha literals (clamped to [1e-4, 1.0])
			//    or registered IScalarPainter names directly.
			auto resolve_rd_alpha = [&]( const char* slotSpec, std::string& outName ) -> bool {
				RISE::IScalarPainterManager* smgr = job.GetScalarPainters();
				RISE::IPainterManager* pmgr = job.GetPainters();
				if( smgr && smgr->GetItem( slotSpec ) ) {
					outName = slotSpec;
					return true;
				}
				if( pmgr && smgr ) {
					RISE::IPainter* pColor = pmgr->GetItem( slotSpec );
					if( pColor ) {
						// alpha = (0.01 + 0.99 * clamp(R, 0, 1))^2 with a non-finite
						// R reading as 0.5: one clamped, squared channel view (a
						// single source evaluation per lookup), which the
						// `scalar_painter` `painter` form also expresses, so a
						// .RISEscene export rebuilds exactly this.
						const std::string sqName = std::string( slotSpec ) + "::rd_alpha";
						if( !smgr->GetItem( sqName.c_str() ) ) {
							RISE::IScalarPainter* pAlpha = 0;
							RISE::RISE_API_CreateClampedPainterChannelScalarPainter(
								&pAlpha, *pColor, 0, RISE::Scalar( 0.99 ), RISE::Scalar( 0.01 ),
								true, RISE::Scalar( 0.0 ), RISE::Scalar( 1.0 ), RISE::Scalar( 0.5 ), true );
							const bool added = pAlpha && smgr->AddItem( pAlpha, sqName.c_str() );
							RISE::safe_release( pAlpha );
							if( !added ) {
								write_error( error_message, error_message_size,
									"Failed to register clamped alpha wrapper for rough dielectric" );
								return false;
							}
							rec::RecordClampedChannelScalar( sqName, slotSpec, 0, 0.99, 0.01, 0.0, 1.0, 0.5, true );
						}
						outName = sqName;
						return true;
					}
				}
				double litVal = 0.0;
				if( parse_scalar_literal( slotSpec, litVal ) ) {
					const double clamped = std::max( 1.0e-4, std::min( 1.0, litVal ) );
					char buf[64];
					std::snprintf( buf, sizeof( buf ), "%.9g", clamped );
					outName = buf;
					return true;
				}
				const std::string msg = std::string( "Rough dielectric alpha '" ) + slotSpec +
					"' is neither a registered painter nor a finite numeric literal";
				write_error( error_message, error_message_size, msg.c_str() );
				return false;
			};

			std::string alphaXName;
			std::string alphaYName;
			if( !resolve_rd_alpha( material.alpha_x_painter_name, alphaXName ) ||
				!resolve_rd_alpha( material.alpha_y_painter_name, alphaYName ) )
			{
				return false;
			}

			if( rec::AddRoughDielectricMaterial( job,
				material_name, iorName.c_str(), alphaXName.c_str(), alphaYName.c_str() ) )
			{
				return true;
			}
			write_error( error_message, error_message_size, "Failed to create a rough dielectric material" );
			return false;
		}

		case RISE_BLENDER_MATERIAL_DIFFUSE_TRANSMISSION:
		{
			const char* reflName = ( material.diffuse_painter_name && material.diffuse_painter_name[0] )
				? material.diffuse_painter_name : "none";
			const char* transName = ( material.tau_painter_name && material.tau_painter_name[0] )
				? material.tau_painter_name : "none";
			if( rec::AddDiffuseTransmissionMaterial( job, material_name, reflName, transName ) ) {
				return true;
			}
			write_error( error_message, error_message_size, "Failed to create a diffuse transmission material" );
			return false;
		}

		case RISE_BLENDER_MATERIAL_OREN_NAYAR_EON:
		{
			if( !material.diffuse_painter_name || !material.diffuse_painter_name[0] ||
				!material.roughness_painter_name || !material.roughness_painter_name[0] )
			{
				write_error( error_message, error_message_size,
					"Energy-preserving Oren-Nayar material requires diffuse and roughness painters" );
				return false;
			}

			std::string roughArg = material.roughness_painter_name;
			{
				RISE::IScalarPainterManager* smgr = job.GetScalarPainters();
				RISE::IPainterManager* pmgr = job.GetPainters();
				if( smgr && !smgr->GetItem( material.roughness_painter_name ) &&
					pmgr && pmgr->GetItem( material.roughness_painter_name ) )
				{
					roughArg = resolve_material_scalar_slot(
						job, material.roughness_painter_name, "0.5", /*square=*/false );
				}
			}

			if( rec::AddOrenNayarMaterialModel( job,
				material_name, material.diffuse_painter_name, roughArg.c_str(), "energy_preserving" ) )
			{
				return true;
			}
			write_error( error_message, error_message_size,
				"Failed to create an energy-preserving Oren-Nayar material" );
			return false;
		}
		}

		write_error( error_message, error_message_size, "Encountered an unsupported material model" );
		return false;
	}

	//! Name of a shared uniform colour painter, registered on first use.
	std::string ensure_uniform_color_painter( RISE::IJobPriv& job, const char* name, const double value )
	{
		RISE::IPainterManager* pmgr = job.GetPainters();
		if( pmgr && pmgr->GetItem( name ) ) {
			return name;
		}
		double rgb[3] = { value, value, value };
		return rec::AddUniformColorPainter( job, name, rgb, "Rec709RGB_Linear" ) ? std::string( name ) : std::string();
	}

	//! Cycles' estimate of a metal's complex index once a thin film is
	//! present (intern/cycles/kernel/closure/bsdf_microfacet.h, F82_TINT;
	//! inputs as set up in kernel/svm/closure.h): Gulbrandsen's "Artist
	//! Friendly Metallic Fresnel" with r = min(F0, 0.999) and g = the
	//! F82-tint reflectance at cos 1/7 = saturate(min(tint, 1) *
	//! Schlick(F0, 1/7)) -- Cycles clamps the tint to 1 and saturates g, so
	//! g <= 1 and F(0) = r always.  One deliberate difference remains: when
	//! a film is present Cycles takes the film/substrate reflectance
	//! MAGNITUDE from the F82 model and only the phase from (n, k); RISE's
	//! thin-film Fresnel uses the exact conductor Fresnel of (n, k) for both,
	//! so the two agree at normal incidence and drift apart off-normal.
	void cycles_thin_film_metal_nk( const double f0, const double tint, double& n, double& k )
	{
		const double f0Clamped = std::min( 1.0, std::max( 0.0, f0 ) );
		const double r = std::min( 0.999, f0Clamped );
		const double schlick = f0Clamped + ( 1.0 - f0Clamped ) * std::pow( 1.0 - 1.0 / 7.0, 5.0 );
		const double g = std::min( 1.0, std::max( 0.0, std::min( 1.0, tint ) * schlick ) );
		const double sqrtR = std::sqrt( r );
		const double nMax = ( 1.0 + sqrtR ) / ( 1.0 - sqrtR );
		const double nMin = ( 1.0 - r ) / ( 1.0 + r );
		n = nMax * ( 1.0 - g ) + nMin * g;
		const double k2 = ( r * ( n + 1.0 ) * ( n + 1.0 ) - ( n - 1.0 ) * ( n - 1.0 ) ) / ( 1.0 - r );
		k = std::sqrt( std::max( 0.0, k2 ) );
	}

	//! ABI v18.  A metal substrate under a thin film, as wavelength-varying
	//! n(lambda), k(lambda) painters.  RISE's thin-film Fresnel is evaluated
	//! per WAVELENGTH (exactly on the spectral path, by a spectral integral
	//! per shading call on the RGB path -- ThinFilm::ReflectanceConductor-
	//! RGBSpectral), so the substrate must be a spectrum, not an RGB triple:
	//! handing it the per-channel Cycles n, k as an "r g b" literal spreads
	//! them over 450/550/650 nm, which badly desaturated a saturated metal
	//! under a vanishing film (an earlier revision).  Instead the
	//! Base Color (F0) and Specular Tint are uplifted to reflectance spectra
	//! by the same Jakob-Hanika path every material uses (ReflectanceColorNM)
	//! and Cycles' estimate is applied at each wavelength, so F(0) = F0 at
	//! every wavelength.  Sampled every 5 nm over 300-900 nm.  (On the RGB
	//! path the per-call spectral integration still leaves a residual for
	//! saturated metals: BlenderBridgeMaterialsTest's ThinFilmDispersion sub-suite pins it.)
	bool register_thin_film_metal_substrate(
		RISE::IJobPriv& job,
		const std::string& registerName,
		const double f0[3],
		const double tint[3],
		std::string& nName,
		std::string& kName
	)
	{
		RISE::IPainterManager* pmgr = job.GetPainters();
		RISE::IScalarPainterManager* smgr = job.GetScalarPainters();
		if( !pmgr || !smgr ) {
			return false;
		}
		const std::string f0Name = registerName + "::tf_f0";
		const std::string tintName = registerName + "::tf_tint";
		double f0Rgb[3] = { f0[0], f0[1], f0[2] };
		double tintRgb[3] = { tint[0], tint[1], tint[2] };
		if( !rec::AddUniformColorPainter( job, f0Name.c_str(), f0Rgb, "Rec709RGB_Linear" ) ||
		    !rec::AddUniformColorPainter( job, tintName.c_str(), tintRgb, "Rec709RGB_Linear" ) ) {
			return false;
		}
		const RISE::IPainter* f0Painter = pmgr->GetItem( f0Name.c_str() );
		const RISE::IPainter* tintPainter = pmgr->GetItem( tintName.c_str() );
		if( !f0Painter || !tintPainter ) {
			return false;
		}

		// Uniform painters ignore the hit record; any valid one will do.
		RISE::RasterizerState rs = { 0, 0 };
		const RISE::RayIntersectionGeometric ri(
			RISE::Ray( RISE::Point3( 0, 0, 0 ), RISE::Vector3( 0, 0, 1 ) ), rs );

		std::vector<std::pair<RISE::Scalar, RISE::Scalar>> nSamples, kSamples;
		for( int nm = 300; nm <= 900; nm += 5 ) {
			const RISE::Scalar lambda = RISE::Scalar( nm );
			double n = 1.0, k = 0.0;
			cycles_thin_film_metal_nk(
				RISE::ReflectanceColorNM( *f0Painter, ri, lambda ),
				RISE::ReflectanceColorNM( *tintPainter, ri, lambda ), n, k );
			nSamples.emplace_back( lambda, RISE::Scalar( n ) );
			kSamples.emplace_back( lambda, RISE::Scalar( k ) );
		}

		nName = registerName + "::tf_n";
		kName = registerName + "::tf_k";
		RISE::IScalarPainter* nPainter = 0;
		RISE::IScalarPainter* kPainter = 0;
		RISE::RISE_API_CreatePiecewiseLinearScalarPainter( &nPainter, nSamples );
		RISE::RISE_API_CreatePiecewiseLinearScalarPainter( &kPainter, kSamples );
		bool ok = nPainter && kPainter;
		if( ok ) ok = smgr->AddItem( nPainter, nName.c_str() );
		if( ok ) ok = smgr->AddItem( kPainter, kName.c_str() );
		if( nPainter ) nPainter->release();
		if( kPainter ) kPainter->release();
		if( ok ) {
			rec::RecordPiecewiseScalar( nName, nSamples );
			rec::RecordPiecewiseScalar( kName, kSamples );
		}
		return ok;
	}

	//! ABI v18.  The base of a Principled material carrying a Thin Film:
	//! a `ggx_material` in `thinfilm` Fresnel mode (an Airy thin film over
	//! the substrate n + i k), registered under `registerName` in place of
	//! the PBR painter graph.  Sheen/coat wraps and deferred emission layer
	//! over it exactly as over the PBR base.  Isotropic: alpha = roughness^2
	//! (the exporter warns when Anisotropic is set).
	bool add_thin_film_ggx_base(
		RISE::IJobPriv& job,
		const rise_blender_material& material,
		const std::string& registerName,
		const char* emissive,
		char* error_message,
		const size_t error_message_size
	)
	{
		// Accept what AddPBRMetallicRoughnessMaterial accepts: a registered
		// painter, or a numeric literal (a direct API caller may pass ".3").
		RISE::IPainterManager* pmgr = job.GetPainters();
		std::string alpha;
		double roughnessLiteral = 0.0;
		if( pmgr && pmgr->GetItem( material.roughness_painter_name ) ) {
			alpha = resolve_material_scalar_slot( job, material.roughness_painter_name, std::string(), /*square*/ true );
		} else if( parse_scalar_literal( material.roughness_painter_name, roughnessLiteral ) ) {
			char literal[64];
			std::snprintf( literal, sizeof( literal ), "%.9g", roughnessLiteral * roughnessLiteral );
			alpha = literal;
		}
		if( alpha.empty() ) {
			write_error( error_message, error_message_size, "Failed to derive the thin-film GGX roughness (roughness must be a registered painter or a number)" );
			return false;
		}

		// A metal's diffuse is black, so only a dielectric needs Base Color.
		const bool conductor = material.thin_film_conductor != 0;
		std::string baseColor = material.base_color_painter_name ? material.base_color_painter_name : "";
		if( !conductor && ( !pmgr || !pmgr->GetItem( baseColor.c_str() ) ) ) {
			// "v" or "r g b" literal (whole string) -> a uniform painter.
			double rgb[3] = { 0, 0, 0 };
			int consumed = 0;
			int got = std::sscanf( baseColor.c_str(), "%lf %lf %lf %n", &rgb[0], &rgb[1], &rgb[2], &consumed );
			if( got != 3 || baseColor.c_str()[consumed] != 0 ) {
				consumed = 0;
				got = std::sscanf( baseColor.c_str(), "%lf %n", &rgb[0], &consumed ) == 1 && baseColor.c_str()[consumed] == 0 ? 1 : 0;
				rgb[1] = rgb[2] = rgb[0];
			}
			baseColor = registerName + "::tf_base";
			if( got == 0 || !rec::AddUniformColorPainter( job, baseColor.c_str(), rgb, "Rec709RGB_Linear" ) ) {
				write_error( error_message, error_message_size, "Thin-film material's base_color is neither a registered painter nor a colour literal" );
				return false;
			}
		}

		const std::string white = ensure_uniform_color_painter( job, "__rise_blender_thinfilm_white", 1.0 );
		const std::string black = ensure_uniform_color_painter( job, "__rise_blender_thinfilm_black", 0.0 );
		if( white.empty() || black.empty() ) {
			write_error( error_message, error_message_size, "Failed to create thin-film helper painters" );
			return false;
		}

		// A metal's colour is carried entirely by its n, k: no diffuse,
		// untinted specular.  A dielectric keeps Base Color as its
		// diffuse and Specular Tint as the tint on the film's reflectance.
		const std::string diffuse = conductor ? black : baseColor;
		const std::string specular = ( !conductor && material.specular_color_painter_name && material.specular_color_painter_name[0] )
			? std::string( material.specular_color_painter_name ) : white;

		// Substrate: a real dielectric index (k = 0), or the per-wavelength
		// metal built above.
		std::string substrateN, substrateK;
		if( conductor ) {
			if( !register_thin_film_metal_substrate( job, registerName,
			        material.thin_film_metal_f0, material.thin_film_metal_tint, substrateN, substrateK ) ) {
				write_error( error_message, error_message_size, "Failed to build the thin-film metal substrate" );
				return false;
			}
		} else {
			if( !( material.thin_film_dielectric_ior > 0.0 ) ) {
				write_error( error_message, error_message_size, "Thin-film dielectric substrate needs a positive thin_film_dielectric_ior" );
				return false;
			}
			char iorLiteral[64];
			std::snprintf( iorLiteral, sizeof( iorLiteral ), "%.9g", material.thin_film_dielectric_ior );
			substrateN = iorLiteral;
			substrateK = "0";
		}

		char filmIor[64];
		std::snprintf( filmIor, sizeof( filmIor ), "%.9g", material.thin_film_ior > 0.0 ? material.thin_film_ior : 1.33 );
		char filmThickness[64];
		std::snprintf( filmThickness, sizeof( filmThickness ), "%.9g", material.thin_film_thickness );

		if( !rec::AddGGXEmissiveMaterial( job,
			registerName.c_str(),
			diffuse.c_str(),
			specular.c_str(),
			alpha.c_str(),
			alpha.c_str(),
			substrateN.c_str(),
			substrateK.c_str(),
			emissive,
			material.emissive_scale > 0.0 ? material.emissive_scale : 1.0,
			"thinfilm",
			"none",
			filmIor,
			"none",
			filmThickness ) )
		{
			write_error( error_message, error_message_size, "Failed to create a thin-film GGX material" );
			return false;
		}
		return true;
	}

	bool add_pbr_metallic_roughness_material(
		RISE::IJobPriv& job,
		const rise_blender_material& material,
		char* error_message,
		const size_t error_message_size
	)
	{
		// AddPBRMetallicRoughnessMaterial bakes emission into the
		// material itself -- fine when there's no sheen wrap ahead of
		// it, so the no-sheen path below still needs no Luminaire
		// wrapper.  Painter slots default to RISE's documented
		// sentinels when the bridge passes null: specular_factor="1.0",
		// specular_color="none" (untinted), anisotropy_factor="0.0",
		// anisotropy_rotation="0.0".  emissive="none" disables.
		const char* base_color = material.base_color_painter_name;
		const char* metallic = material.metallic_painter_name;
		const char* roughness = material.roughness_painter_name;
		if( !base_color || !metallic || !roughness ) {
			write_error( error_message, error_message_size, "PBR metallic-roughness material missing base_color/metallic/roughness" );
			return false;
		}

		const char* emissive = ( material.emission_painter_name && material.emission_painter_name[0] )
			? material.emission_painter_name : "none";
		const char* specular_factor = ( material.specular_factor_painter_name && material.specular_factor_painter_name[0] )
			? material.specular_factor_painter_name : "1.0";
		const char* specular_color = ( material.specular_color_painter_name && material.specular_color_painter_name[0] )
			? material.specular_color_painter_name : "none";
		const char* anisotropy_factor = ( material.anisotropy_factor_painter_name && material.anisotropy_factor_painter_name[0] )
			? material.anisotropy_factor_painter_name : "0.0";
		const char* anisotropy_rotation = ( material.anisotropy_rotation_painter_name && material.anisotropy_rotation_painter_name[0] )
			? material.anisotropy_rotation_painter_name : "0.0";

		// ABI v12 / DL-18 (docs/DEBT_LEDGER.md; source heading
		// CLOTH_FABRIC_DESIGN.md §15 item 13).  When Principled's Sheen
		// contributes, the PBR material this function builds is NOT the
		// final one: it registers under an INTERMEDIATE name and a
		// `fabric_material` sheen layer wraps it under the requested
		// `material.name` -- exactly the `pbrRegisterName` mechanism
		// GLTFSceneImporter.cpp's own KHR_materials_sheen handling uses
		// (see that file's "Sheen layer, via fabric_material" block).
		// The anisotropic GGX this call builds (alphaX/alphaY,
		// tangent_rotation, above) is already baked into that
		// intermediate base, so a material with BOTH Sheen and
		// Anisotropic set gets fabric-over-anisotropic-GGX for free --
		// no separate composition step needed.
		const bool hasSheen = ( material.sheen_color_painter_name && material.sheen_color_painter_name[0] );

		// ABI v13 / DL-186 (docs/DEBT_LEDGER.md).  Coat contributes when
		// either the numeric fallback is positive or a texture overrides
		// it -- the same two-way gate `resolve_material_scalar_slot`'s
		// callers already use for `sheen_roughness_texture_painter_name`
		// (a texture can drive the weight above zero even when the
		// numeric fallback field itself is left at its exporter default).
		const bool hasCoatTexture = ( material.coat_weight_texture_painter_name && material.coat_weight_texture_painter_name[0] );
		const bool hasCoat = hasCoatTexture || ( material.coat_weight > 0.0 );

		const bool hasEmission = ( material.emission_painter_name && material.emission_painter_name[0] );
		const std::string finalName = material.name;

		// Sheen takes priority over coat for THIS particular
		// intermediate-name choice (the raw PBR base), mirroring
		// GLTFSceneImporter.cpp's identical `pbrRegisterName` decision
		// (that file's own comment: "sheen still takes priority over
		// clearcoat when picking THIS particular intermediate name").
		// When both contribute, the fabric (sheen) wrap built over THIS
		// name is in turn wrapped by a `coated_material` layer below
		// (DL-23, docs/DEBT_LEDGER.md, lifted `coated_material`'s
		// refusal of a `FabricMaterial` substrate) -- coat is the
		// OUTERMOST layer when both contribute, matching glTF's own
		// base -> sheen -> clearcoat order; see `BuildCoatWrap`'s
		// `hasCoat` call site inside the `hasSheen` branch below.
		const std::string pbrRegisterName = ( hasSheen || hasCoat ) ? ( finalName + "::pbrbase" ) : finalName;

		// P1 FIX (post-DL-18 review, 2026-09-17).  `FabricMaterial::-
		// IsSupportedSubstrate` (FabricMaterial.h) unconditionally
		// refuses any substrate with `GetEmitter() != 0` -- a real
		// luminaire cannot be re-scattered by a sheen lobe.
		// `AddPBRMetallicRoughnessMaterial` bakes `emissive` into the
		// GGXMaterial it builds UNCONDITIONALLY (`Job::-
		// AddPBRMetallicRoughnessMaterial` -> `RISE_API_-
		// CreateGGXEmissiveMaterial`), so the ORIGINAL code below baked
		// emission into `pbrRegisterName` even when that material was
		// about to become `AddFabricMaterial`'s substrate -- Emission
		// Strength > 0 together with Sheen Weight > 0 on one Principled
		// node made `AddFabricMaterial` refuse ("the substrate is a
		// luminaire") and, because `add_material`'s caller
		// (`rise_blender_scene_to_job`) aborts the WHOLE job on any one
		// material's failure, that single material combination failed
		// the entire render.
		//
		// Fix: when sheen contributes, build the PBR base WITHOUT
		// emission (`pbrEmissive = "none"`) so it is always a legal
		// fabric substrate, then re-attach the emission at the OUTER
		// layer via `AddLambertianLuminaireMaterial` once the fabric
		// wrap exists.  This keeps BOTH the sheen lobe and the
		// emission, rather than dropping one -- `LambertianLuminaire-
		// Material` (LambertianLuminaireMaterial.h) is a fully generic
		// wrapper: it forwards `GetBSDF`/`GetSPF` from whatever
		// `IMaterial` it is handed and builds its OWN `LambertianEmitter`
		// -- the IDENTICAL class `GGXMaterial`'s own emissive
		// constructor uses (GGXMaterial.h) -- so the rendered emission
		// is physically indistinguishable from baking it directly into
		// the GGX base; `add_material`'s own non-PBR branch a few lines
		// below already wraps an arbitrary surface material this exact
		// way for every emissive non-PBR material shipped to date.
		const char* pbrEmissive = ( hasSheen || hasCoat ) ? "none" : emissive;

		if( material.thin_film_thickness > 0.0 ) {
			if( !add_thin_film_ggx_base( job, material, pbrRegisterName, pbrEmissive, error_message, error_message_size ) ) {
				return false;
			}
		}
		else if( !rec::AddPBRMetallicRoughnessMaterial( job,
			pbrRegisterName.c_str(),
			base_color,
			metallic,
			roughness,
			1.5,                              // ior — preserved for API stability, ignored
			pbrEmissive,
			material.emissive_scale > 0.0 ? material.emissive_scale : 1.0,
			specular_factor,
			specular_color,
			anisotropy_factor,
			anisotropy_rotation ) )
		{
			write_error( error_message, error_message_size, "Failed to create a PBR metallic-roughness material" );
			return false;
		}

		if( !hasSheen && !hasCoat ) {
			return true;
		}

		// Shared coat-wrap builder (DL-23 follow-up, docs/DEBT_LEDGER.md /
		// docs/IMPROVEMENTS.md "Clearcoat over `fabric_material`"):
		// `CoatedMaterial::IsSupportedSubstrate` now accepts a
		// `FabricMaterial`, so this is reused both when coat wraps the
		// bare PBR base directly (hasCoat && !hasSheen, below) and when
		// it wraps the sheen's OWN `fabric_material` result (hasCoat &&
		// hasSheen, in the `hasSheen` branch below) -- matching glTF's
		// identical base -> sheen -> clearcoat layer order
		// (`GLTFSceneImporter.cpp`'s own `BuildClearcoatWrap` lambda is
		// the C++ importer's twin of this one).  `coat_roughness` arrives
		// as Blender's PERCEPTUAL roughness [0,1]; `coated_material`'s
		// own `coat_roughness` slot is a GGX alpha, so it is SQUARED here
		// -- the identical conversion GLTFSceneImporter.cpp applies to
		// `clearcoat_roughness_factor` (that file's own comment:
		// "passing the perceptual value straight through would silently
		// render a coat about sqrt too rough").  Applied to the NUMERIC
		// fallback here; the TEXTURE-driven branch needs the IDENTICAL
		// per-texel squaring, so `square=true` is passed to
		// `resolve_material_scalar_slot` below rather than assuming (as
		// an earlier revision of this comment wrongly did) that a bound
		// texture "already encodes the desired alpha directly" -- review
		// found that assumption false (`CoatedBRDF::GetCoatRoughness()`
		// read alpha 0.25 on the numeric path vs 0.5 on the texture path
		// for the SAME authored value 0.5, a 2x divergence) and the
		// review is what added the `square` parameter.
		// `sheen_roughness_texture_painter_name` (below, in the `hasSheen`
		// branch) is a genuinely DIFFERENT case, not a counter-example:
		// Charlie alpha is never squared from a perceptual value on
		// EITHER its numeric or texture path, so `square=false` (the
		// default) there is correct, not merely unaudited.
		auto BuildCoatWrap = [&]( const std::string& coatOutputName, const std::string& substrateName ) -> bool {
			char weightLiteral[64];
			std::snprintf( weightLiteral, sizeof( weightLiteral ), "%.9g", material.coat_weight );
			const std::string coatWeight = resolve_material_scalar_slot(
				job, material.coat_weight_texture_painter_name, weightLiteral );

			const double coatRoughSq = material.coat_roughness * material.coat_roughness;
			char roughLiteral[64];
			std::snprintf( roughLiteral, sizeof( roughLiteral ), "%.9g", coatRoughSq );
			const std::string coatRoughness = resolve_material_scalar_slot(
				job, material.coat_roughness_texture_painter_name, roughLiteral, /*square*/ true );

			char iorLiteral[64];
			std::snprintf( iorLiteral, sizeof( iorLiteral ), "%.9g",
				material.coat_ior > 0.0 ? material.coat_ior : 1.5 );

			const char* coatTint = ( material.coat_tint_painter_name && material.coat_tint_painter_name[0] )
				? material.coat_tint_painter_name : "none";

			// ABI v14 / DL-192 (docs/DEBT_LEDGER.md): Blender's Coat
			// Normal socket -- an already-registered COLOUR painter (a
			// Normal Map node, textured) applied ONLY to the coat's own
			// GGX lobe.  NULL/empty = no perturbation (the pre-v14
			// default, via `AddCoatedMaterialEx`'s own "none" sentinel).
			const char* coatNormal = ( material.coat_normal_painter_name && material.coat_normal_painter_name[0] )
				? material.coat_normal_painter_name : "none";

			return rec::AddCoatedMaterialEx( job,
				coatOutputName.c_str(),
				substrateName.c_str(),
				coatWeight.c_str(),
				iorLiteral,
				coatRoughness.c_str(),
				"0.0",			// coat_thickness -- no Blender Principled equivalent, clear film
				"0.0",			// coat_absorption -- no Blender Principled equivalent, clear film
				coatTint,
				coatNormal,
				material.coat_normal_scale > 0.0 ? material.coat_normal_scale : 1.0 );
		};

		// `wrapRegisterName` names whichever layer (sheen, coat, or
		// coat-over-sheen) is the LAST one built over `pbrRegisterName`
		// -- the substrate the deferred emission wrapper below re-attaches
		// over.  Set by whichever branch runs.
		std::string wrapRegisterName;

		if( hasSheen ) {
			char roughnessLiteral[64];
			std::snprintf( roughnessLiteral, sizeof( roughnessLiteral ), "%.9g", material.sheen_roughness );
			const std::string sheenRoughness = resolve_material_scalar_slot(
				job, material.sheen_roughness_texture_painter_name, roughnessLiteral );

			// The fabric (sheen) wrap's register name.  When coat ALSO
			// contributes, the fabric result feeds a `coated_material`
			// wrap below as ITS substrate, so the fabric layer is NEVER
			// `finalName` in that case, regardless of whether emission
			// also contributes.  Otherwise unchanged from before: an
			// intermediate name when emission contributes (a
			// `LambertianLuminaireMaterial` layer re-attaches it under
			// `finalName`, see below), or `finalName` directly.
			const std::string fabricRegisterName =
				hasCoat     ? ( finalName + "::sheenbase_undercoat" ) :
				hasEmission ? ( finalName + "::sheenbase" ) :
				              finalName;

			// `fabric` = "custom" (no preset seeding -- Blender's
			// Principled Sheen carries no fabric-type concept, matching
			// GLTFSceneImporter.cpp's identical choice for
			// KHR_materials_sheen) and `weave_rotation` = "0.0"
			// (Blender's Sheen model has no weave-direction concept
			// either; the anisotropic-GGX case above already carries
			// its own `tangent_rotation`).
			if( !rec::AddFabricMaterial( job,
				fabricRegisterName.c_str(),
				"custom",
				pbrRegisterName.c_str(),
				material.sheen_color_painter_name,
				sheenRoughness.c_str(),
				"0.0" ) )
			{
				write_error( error_message, error_message_size, "Failed to create a fabric (sheen) material wrap" );
				return false;
			}
			wrapRegisterName = fabricRegisterName;

			// ----- Coat OVER sheen, via coated_material -----
			// LAYERING DECISION (DL-186, docs/BLENDER_MATERIAL_-
			// TRANSLATION.md "Coat and Subsurface"), UPDATED (DL-23
			// follow-up): glTF's own KHR_materials_clearcoat +
			// KHR_materials_sheen combination (GLTFSceneImporter.cpp) used
			// to skip clearcoat and keep sheen because `coated_material`'s
			// substrate allowlist did not accept a `fabric_material`
			// result -- that blocker was lifted by DL-23
			// (docs/DEBT_LEDGER.md, closed 2026-09-14), and both importers'
			// wiring have since been updated to compose the coat over the
			// sheen result instead of dropping it.
			if( hasCoat ) {
				const std::string coatOverSheenName = hasEmission ? ( finalName + "::coatoversheenbase" ) : finalName;
				if( !BuildCoatWrap( coatOverSheenName, fabricRegisterName ) ) {
					write_error( error_message, error_message_size, "Failed to create a coated material wrap over the fabric (sheen) material" );
					return false;
				}
				wrapRegisterName = coatOverSheenName;
			}
		} else {
			// hasCoat && !hasSheen: coat wraps the PBR base directly.
			const std::string coatRegisterName = hasEmission ? ( finalName + "::coatbase" ) : finalName;

			if( !BuildCoatWrap( coatRegisterName, pbrRegisterName ) ) {
				write_error( error_message, error_message_size, "Failed to create a coated material wrap" );
				return false;
			}
			wrapRegisterName = coatRegisterName;
		}

		if( !hasEmission ) {
			return true;
		}

		// Re-attach the emission the PBR base above deliberately did
		// NOT bake in, now that the sheen/coat wrap is a legal
		// (non-emissive) IMaterial to layer it over.
		if( !rec::AddLambertianLuminaireMaterial( job,
			finalName.c_str(),
			material.emission_painter_name,
			wrapRegisterName.c_str(),
			material.emissive_scale > 0.0 ? material.emissive_scale : 1.0 ) )
		{
			write_error( error_message, error_message_size, "Failed to create an emissive wrapper over the sheen/coat material" );
			return false;
		}
		return true;
	}

	//! ABI v13 / DL-186.  Adds a `randomwalk_sss_material` from
	//! Principled BSDF Subsurface inputs, ALREADY CONVERTED to
	//! sigma_a/sigma_s inline literals by exporter.py (see the field
	//! comments on `rise_blender_material` above).  A separate model
	//! from `add_pbr_metallic_roughness_material` -- it REPLACES the
	//! surface entirely rather than wrapping a PBR base, matching
	//! Blender's own diffuse/SSS blend-by-weight behaviour (mirrors
	//! this file's pre-existing PBR-vs-DIELECTRIC mutual exclusivity
	//! for Transmission).  Emission still layers on top via the same
	//! generic `AddLambertianLuminaireMaterial` wrapper every other
	//! emissive branch in this file uses.
	bool add_randomwalk_sss_material(
		RISE::IJobPriv& job,
		const rise_blender_material& material,
		char* error_message,
		const size_t error_message_size
	)
	{
		if( !material.subsurface_absorption || !material.subsurface_absorption[0] ||
		    !material.subsurface_scattering || !material.subsurface_scattering[0] ) {
			write_error( error_message, error_message_size,
				"Random-walk SSS material missing subsurface_absorption/subsurface_scattering" );
			return false;
		}

		const bool hasEmission = ( material.emission_painter_name && material.emission_painter_name[0] );
		const std::string finalName = material.name;
		const std::string sssRegisterName = hasEmission ? ( finalName + "::sssbase" ) : finalName;

		char iorLiteral[64];
		std::snprintf( iorLiteral, sizeof( iorLiteral ), "%.9g",
			material.subsurface_ior > 0.0 ? material.subsurface_ior : 1.4 );
		char gLiteral[64];
		std::snprintf( gLiteral, sizeof( gLiteral ), "%.9g", material.subsurface_g );
		char roughLiteral[64];
		std::snprintf( roughLiteral, sizeof( roughLiteral ), "%.9g", material.subsurface_roughness );

		if( !rec::AddRandomWalkSSSMaterial( job,
			sssRegisterName.c_str(),
			iorLiteral,
			material.subsurface_absorption,
			material.subsurface_scattering,
			gLiteral,
			roughLiteral,
			"64" ) )		// max_bounces -- matches scenes/Tests/SubsurfaceScattering's own convention
		{
			write_error( error_message, error_message_size, "Failed to create a random-walk SSS material" );
			return false;
		}

		if( !hasEmission ) {
			return true;
		}

		if( !rec::AddLambertianLuminaireMaterial( job,
			finalName.c_str(),
			material.emission_painter_name,
			sssRegisterName.c_str(),
			material.emissive_scale > 0.0 ? material.emissive_scale : 1.0 ) )
		{
			write_error( error_message, error_message_size, "Failed to create an emissive wrapper over the random-walk SSS material" );
			return false;
		}
		return true;
	}

    // ABI v14 Alpha socket payload now binds material intersection coverage.
    // A linked Alpha texture replaces the numeric socket value, matching Blender.
    // The historical helper name and exported shader name remain ABI-compatible;
    // no alpha shader operation is installed on top of the material property.
	bool wire_alpha_shader_for_material(
		RISE::IJobPriv& job,
		const rise_blender_material& material,
		char* error_message,
		const size_t error_message_size,
		const std::unordered_set<std::string>* expression_painters = 0
	)
	{
		if( material.alpha_mode == RISE_BLENDER_ALPHA_OPAQUE ) {
			return true;
		}

		const std::string matName = material.name;
        char alphaLiteral[32];
        std::snprintf(alphaLiteral, sizeof(alphaLiteral), "%.17g", double(material.alpha));
        std::string alpha = alphaLiteral;
        if (material.alpha_texture_painter_name && material.alpha_texture_painter_name[0]) {
            alpha = matName + ".alpha";
            // Scalar ExpressionPainters carry their scalar in RGB (alpha is always 1.0),
            // whereas RGBA image textures carry coverage in channel 3 (CHAN_A).
            const unsigned int alphaChannel =
                (expression_painters && expression_painters->count(material.alpha_texture_painter_name)) ? 0u : 3u;
            if (!rec::AddPainterChannelScalarPainter( job, alpha.c_str(), material.alpha_texture_painter_name, alphaChannel, 1, 0)) {
                write_error(error_message, error_message_size, "Failed to bind scalar alpha texture");
                return false;
            }
        }
        if (!rec::SetMaterialAlpha( job, matName.c_str(), alpha.c_str(),
            material.alpha_mode == RISE_BLENDER_ALPHA_CLIP ? "mask" : "blend", material.alpha_threshold)) {
            write_error(error_message, error_message_size, "Failed to bind material alpha coverage");
            return false;
        }
        // ABI-v14 exporters may still bind this name. Keep its ordinary
        // shading response, with coverage applied only by traversal.
        const char* ops[] = {"DefaultEmission", "DefaultDirectLighting"};
        const unsigned int lo[] = {0,0}, hi[] = {100,100};
        const char operations[] = {'+','+'};
        if (!rec::AddAdvancedShader( job, (matName + ".shader").c_str(), 2, ops, lo, hi, operations)) {
            write_error(error_message, error_message_size, "Failed to register material alpha compatibility shader");
            return false;
        }

		return true;
	}

	//! ABI v21: resolve a mix weight (or pass-through weight) slot to an
	//! argument accepted by `IJob::AddMixMaterial`: either an existing
	//! `IScalarPainter` name, a registered colour `IPainter` name wrapped
	//! via channel R in `PainterChannelScalarPainter`, or an inline numeric
	//! literal.  Fails loudly on unknown names rather than silently dropping
	//! a weight expression.
	bool resolve_mix_weight_slot(
		RISE::IJobPriv& job,
		const char* slotSpec,
		std::string& outName,
		char* error_message,
		const size_t error_message_size
	)
	{
		if( !slotSpec || !slotSpec[0] || std::strcmp( slotSpec, "none" ) == 0 ) {
			write_error( error_message, error_message_size, "Mix material child is missing a weight painter or literal" );
			return false;
		}

		RISE::IScalarPainterManager* smgr = job.GetScalarPainters();
		RISE::IPainterManager* pmgr = job.GetPainters();
		if( smgr && smgr->GetItem( slotSpec ) ) {
			outName = slotSpec;
			return true;
		}

		if( pmgr && smgr ) {
			RISE::IPainter* pColor = pmgr->GetItem( slotSpec );
			if( pColor ) {
				const std::string wrapperName = std::string( slotSpec ) + "::mixweight";
				if( !smgr->GetItem( wrapperName.c_str() ) ) {
					RISE::IScalarPainter* pScalar = 0;
					RISE::RISE_API_CreatePainterChannelScalarPainter(
						&pScalar, *pColor, 0, RISE::Scalar( 1.0 ), RISE::Scalar( 0.0 ) );
					if( !pScalar ) {
						write_error( error_message, error_message_size,
							"Failed to create scalar wrapper for mix weight painter" );
						return false;
					}
					const bool added = smgr->AddItem( pScalar, wrapperName.c_str() );
					pScalar->release();
					if( !added ) {
						write_error( error_message, error_message_size,
							"Failed to register scalar wrapper for mix weight painter" );
						return false;
					}
					rec::RecordChannelScalar( wrapperName, slotSpec, 0, 1.0, 0.0 );
				}
				outName = wrapperName;
				return true;
			}
		}

		double literalVal = 0.0;
		if( parse_scalar_literal( slotSpec, literalVal ) ) {
			outName = slotSpec;
			return true;
		}

		const std::string msg = std::string( "Mix material weight '" ) + slotSpec +
			"' is neither a registered painter nor a finite numeric literal";
		write_error( error_message, error_message_size, msg.c_str() );
		return false;
	}

	//! ABI v21: create a RISE `mix_material` from `rise_blender_material`'s
	//! `mix_children` array and optional `mix_passthrough_painter_name`.
	bool add_mix_material(
		RISE::IJobPriv& job,
		const rise_blender_material& material,
		char* error_message,
		const size_t error_message_size
	)
	{
		if( material.emission_painter_name && material.emission_painter_name[0] ) {
			write_error( error_message, error_message_size,
				"Mix material cannot carry outer emission; attach emission to child leaves instead" );
			return false;
		}

		if( material.num_mix_children == 0 || !material.mix_children ) {
			write_error( error_message, error_message_size, "Mix material requires at least one child entry" );
			return false;
		}

		std::vector<std::string> childMats;
		std::vector<std::string> childWeights;
		std::vector<std::string> childMods;
		childMats.reserve( material.num_mix_children );
		childWeights.reserve( material.num_mix_children );
		childMods.reserve( material.num_mix_children );

		for( uint32_t i = 0; i < material.num_mix_children; ++i ) {
			const rise_blender_mix_child& child = material.mix_children[i];
			childMats.push_back( ( child.material_name && child.material_name[0] ) ? child.material_name : "none" );
			std::string resolvedWeight;
			if( !resolve_mix_weight_slot( job, child.weight_painter_name, resolvedWeight, error_message, error_message_size ) ) {
				return false;
			}
			childWeights.push_back( resolvedWeight );
			childMods.push_back( ( child.modifier_name && child.modifier_name[0] ) ? child.modifier_name : "none" );
		}

		std::string passthroughWeight;
		const char* passthroughPtr = 0;
		if( material.mix_passthrough_painter_name && material.mix_passthrough_painter_name[0] &&
			std::strcmp( material.mix_passthrough_painter_name, "none" ) != 0 )
		{
			if( !resolve_mix_weight_slot( job, material.mix_passthrough_painter_name, passthroughWeight, error_message, error_message_size ) ) {
				return false;
			}
			passthroughPtr = passthroughWeight.c_str();
		}

		std::vector<const char*> matPtrs( material.num_mix_children );
		std::vector<const char*> weightPtrs( material.num_mix_children );
		std::vector<const char*> modPtrs( material.num_mix_children );
		for( uint32_t i = 0; i < material.num_mix_children; ++i ) {
			matPtrs[i] = childMats[i].c_str();
			weightPtrs[i] = childWeights[i].c_str();
			modPtrs[i] = childMods[i].c_str();
		}

		std::string mixDiag;
		struct MixDiagSinkGuard {
			std::string* prev;
			explicit MixDiagSinkGuard( std::string& dst ) : prev( RISE::g_cstFinalizeDiagSink ) {
				RISE::g_cstFinalizeDiagSink = &dst;
			}
			~MixDiagSinkGuard() { RISE::g_cstFinalizeDiagSink = prev; }
		} diagGuard( mixDiag );

		if( !rec::AddMixMaterial( job,
			material.name,
			matPtrs.data(),
			weightPtrs.data(),
			modPtrs.data(),
			material.num_mix_children,
			passthroughPtr ) )
		{
			std::string msg = "Failed to create a mix material";
			if( !mixDiag.empty() ) {
				msg += ": " + mixDiag;
			}
			write_error( error_message, error_message_size, msg.c_str() );
			return false;
		}
		return true;
	}

	bool add_material(
		RISE::IJobPriv& job,
		const rise_blender_material& material,
		char* error_message,
		const size_t error_message_size,
		const std::unordered_set<std::string>* expression_painters = 0
	)
	{
		if( !material.name || !material.name[0] ) {
			write_error( error_message, error_message_size, "Encountered a material with no name" );
			return false;
		}

		bool base_ok = false;

		// PBR-MR handles its own emission inside the factory — no
		// Luminaire wrapper needed.
		if( material.model == RISE_BLENDER_MATERIAL_PBR_METALLIC_ROUGHNESS ) {
			base_ok = add_pbr_metallic_roughness_material( job, material, error_message, error_message_size );
		}
		// ABI v13 / DL-186: random-walk SSS handles its own emission
		// wrap internally too (mirrors the PBR-MR branch just above).
		else if( material.model == RISE_BLENDER_MATERIAL_RANDOMWALK_SSS ) {
			base_ok = add_randomwalk_sss_material( job, material, error_message, error_message_size );
		}
		// ABI v21: mix_material must be outermost (leaves own their own
		// emission and modifiers).
		else if( material.model == RISE_BLENDER_MATERIAL_MIX ) {
			base_ok = add_mix_material( job, material, error_message, error_message_size );
		}
		else if( material.emission_painter_name && material.emission_painter_name[0] ) {
			const std::string surface_name = std::string( material.name ) + "::surface";
			if( !create_surface_material( job, material, surface_name.c_str(), error_message, error_message_size ) ) {
				base_ok = false;
			} else if( !rec::AddLambertianLuminaireMaterial( job, material.name, material.emission_painter_name, surface_name.c_str(), 1.0 ) ) {
				write_error( error_message, error_message_size, "Failed to create an emissive material wrapper" );
				base_ok = false;
			} else {
				base_ok = true;
			}
		}
		else {
			base_ok = create_surface_material( job, material, material.name, error_message, error_message_size );
		}

		if( !base_ok ) {
			return false;
		}

		// ABI v14 / DL-214: install shared scalar material coverage over
		// whichever branch above just registered `material.name`.
		return wire_alpha_shader_for_material( job, material, error_message, error_message_size, expression_painters );
	}

	bool add_mesh(
		RISE::IJobPriv& job,
		const rise_blender_mesh& mesh,
		char* error_message,
		const size_t error_message_size
	)
	{
		if( !validate_mesh_payload( mesh, error_message, error_message_size ) ) {
			return false;
		}

        if (mesh.tangent_is_shader_direction > 1) {
            write_error(error_message,error_message_size,"Invalid tangent semantic"); return false;
        }
        const bool added = mesh.tangent_is_shader_direction
            ? job.AddIndexedTriangleMeshGeometryWithShaderDirections(
			mesh.name,
			mesh.vertices,
			mesh.normals,
			mesh.uvs,
			mesh.vertex_indices,
			mesh.uv_indices,
			mesh.normal_indices,
			mesh.num_vertices,
			mesh.num_normals,
			mesh.num_uvs,
			mesh.num_triangles,
			mesh.double_sided != 0,
			mesh.use_face_normals != 0, mesh.tangent_attribute, mesh.num_tangents )
            : job.AddIndexedTriangleMeshGeometryWithTangents(
			mesh.name,
			mesh.vertices,
			mesh.normals,
			mesh.uvs,
			mesh.vertex_indices,
			mesh.uv_indices,
			mesh.normal_indices,
			mesh.num_vertices,
			mesh.num_normals,
			mesh.num_uvs,
			mesh.num_triangles,
			mesh.double_sided != 0,
			mesh.use_face_normals != 0, mesh.tangent_attribute, mesh.num_tangents );
        if (!added)
		{
			write_error( error_message, error_message_size, "Failed to add indexed triangle mesh geometry to the RISE job" );
			return false;
		}

		// ABI v21 — Attach named per-corner RGBA attributes for `mesh_attr3` /
		// `mesh_attr_alpha` expression evaluation.
		if( mesh.num_named_attributes > 0 ) {
			RISE::IGeometryManager* gmgr = job.GetGeometries();
			RISE::IGeometry* pGeom = gmgr ? gmgr->GetItem( mesh.name ) : 0;
			RISE::ITriangleMeshGeometryIndexed5* pMesh5 =
				dynamic_cast<RISE::ITriangleMeshGeometryIndexed5*>( pGeom );
			if( !pMesh5 ) {
				job.RemoveGeometry( mesh.name );
				write_error( error_message, error_message_size,
					"Failed to attach named mesh attributes: geometry does not implement ITriangleMeshGeometryIndexed5" );
				return false;
			}
			for( uint32_t i = 0; i < mesh.num_named_attributes; ++i ) {
				const rise_blender_mesh_attribute& attr = mesh.named_attributes[i];
				if( !pMesh5->AddNamedCornerAttribute( attr.name, attr.rgba, attr.num_corners ) ) {
					job.RemoveGeometry( mesh.name );
					write_error( error_message, error_message_size, "Failed to attach a named per-corner mesh attribute" );
					return false;
				}
			}
		}

		rec::RecordMesh( job, mesh );
		return true;
	}

	bool add_object(
		RISE::IJobPriv& job,
		const rise_blender_object& object,
		char* error_message,
		const size_t error_message_size
	)
	{
		if( !object.name || !object.geometry_name || !object.material_name ) {
			write_error( error_message, error_message_size, "Encountered an object with missing references" );
			return false;
		}

		double zero[3] = { 0.0, 0.0, 0.0 };
		double one[3] = { 1.0, 1.0, 1.0 };

		RISE::RadianceMapConfig object_radiance_map;

		// ABI v14 / DL-193: an object-authored shader override (an
		// already-registered `advanced_shader`, typically the alpha
		// ordinary compatibility chain built for its bound
		// material) -- NULL/empty (the pre-v14 default) keeps the
		// renderer's default per-rasterizer shader, exactly as before.
		const char* shaderName = ( object.shader_name && object.shader_name[0] ) ? object.shader_name : 0;
		// `material "none"` means NO material, as the scene parser reads it
		// (not the job's registered NullMaterial, which IOR-stack seeding
		// treats differently): the export then reloads the same object.
		const char* materialName = ( object.material_name && std::strcmp( object.material_name, "none" ) != 0 ) ?
			object.material_name : 0;

		if( !job.AddObject(
			object.name,
			object.geometry_name,
			materialName,
			object.modifier_name,
			shaderName,
			object_radiance_map,
			zero,
			zero,
			one,
			object.casts_shadows != 0,
			object.receives_shadows != 0 ) )
		{
			const std::string message = std::string( "Failed to create the RISE object '" ) + object.name +
				"' (geometry '" + object.geometry_name + "', material '" + object.material_name + "', modifier '" +
				( object.modifier_name ? object.modifier_name : "none" ) + "', shader '" + ( shaderName ? shaderName : "none" ) + "')";
			write_error( error_message, error_message_size, message.c_str() );
			return false;
		}

		RISE::IObjectPriv* rise_object = job.GetObjects()->GetItem( object.name );
		if( !rise_object ) {
			write_error( error_message, error_message_size, "Failed to retrieve the just-created RISE object" );
			return false;
		}

		rise_object->ClearAllTransforms();
		rise_object->PushTopTransStack( blender_matrix_to_rise_matrix( object.transform ) );
		rise_object->FinalizeTransformations();
		rise_object->SetWorldVisible( object.visible != 0 );

		// ABI v20 — Per-object Cycles Object Info attributes (`osl_object_*`).
		RISE::ObjectInfoData objInfo;
		objInfo.color[0] = object.object_color[0];
		objInfo.color[1] = object.object_color[1];
		objInfo.color[2] = object.object_color[2];
		objInfo.alpha = object.object_color[3];
		objInfo.objectIndex = object.object_index;
		objInfo.random = object.object_random;
		objInfo.particleRandom = object.particle_random;
		rise_object->SetObjectInfo( objInfo );
		rec::RecordObject( object, shaderName );
		return true;
	}

	//
	// Hair / fur (ABI v9; the texture-driven scalar slots are v10).  See
	// rise_blender_hair_material / rise_blender_hair_object in the
	// header for the struct contract, and
	// docs/BLENDER_MATERIAL_TRANSLATION.md's hair section for the
	// Blender-side translation these two consume.
	//
	// EVERYTHING IN THIS BLOCK IS NON-FATAL.  Unlike add_material /
	// add_mesh / add_object above -- which write into `error_message`
	// and abort the whole render -- a hair failure records a warning
	// and skips exactly one groom.  A `.hair` path that went stale
	// between the export and the render (a cleared temp dir, a
	// half-written file) is a routine, recoverable condition; killing a
	// frame the other 400 objects rendered fine over it would be the
	// wrong trade.  The warnings reach the artist through
	// rise_blender_render_result.warnings.
	//
	// The v10 texture-scalar slots degrade one step FURTHER than that:
	// an unresolvable `*_texture_painter_name` does not even skip the
	// material, it falls back to that slot's numeric field and warns.
	// A missing roughness map is a reason to render the groom at its
	// constant roughness, not a reason to lose the groom.
	//

	// Blender-parity rescale for the two melanin concentrations.
	//
	// Cycles and RISE both take (eumelanin, pheomelanin) CONCENTRATIONS
	// and multiply them by a per-pigment sigma_a triple, but the triples
	// differ (docs/BLENDER_MATERIAL_TRANSLATION.md, "Units disclosure"):
	//
	//     pigment      Cycles                  RISE (OMLC, G-anchored)
	//     eumelanin    (0.506, 0.841, 1.653)   (0.518, 0.697, 1.293)
	//     pheomelanin  (0.343, 0.733, 1.924)   (0.232, 0.400, 1.067)
	//
	// At equal concentration RISE absorbs ~17 % less green for eumelanin
	// and ~45 % less for pheomelanin, so the same Melanin / Melanin
	// Redness sliders read lighter and less saturated here than in a
	// Cycles reference.  These two ratios are the green-channel
	// correction that puts the two renderers back on top of each other.
	//
	// GREEN IS THE ANCHOR, and that is the whole approximation: one
	// scalar per pigment cannot match all three channels (the R and B
	// ratios differ -- eumelanin R is 0.977, B is 1.278), so the rescale
	// restores luminance-level parity, not a per-channel match.  Green
	// carries most of the luminance and is the channel RISE's own
	// triples are anchored on, which is why it is the one chosen.
	//
	// DEFAULT ON, decided in this slice (P2-D): the add-on's job is to
	// render the artist's Blender scene, and an artist who dialled a
	// groom in against Cycles' viewport expects that groom back.  The
	// physical-anchoring alternative would silently re-light their
	// asset.  Per-material and switchable: clear
	// `apply_melanin_parity_rescale` to get RISE's own OMLC-anchored
	// absorption instead.  The .RISEscene export (rise_blender_export_scene)
	// runs this same translation, so the exported `hair_material` carries
	// the RESCALED concentrations: the file renders what the bridge renders.
	const double kEumelaninBlenderParityScale   = 0.841 / 0.697;	// ~1.2066
	const double kPheomelaninBlenderParityScale = 0.733 / 0.400;	// ~1.8325

	void record_warning( std::vector<std::string>& warnings, const std::string& message )
	{
		warnings.push_back( message );
		// Also into the RISE log, so a headless / non-Blender caller
		// that ignores the result struct's warnings still sees it.
		RISE::GlobalLog()->PrintEx( RISE::eLog_Warning, "%s", message.c_str() );
	}

	std::string quoted_name( const char* name )
	{
		return std::string( "'" ) + ( name && name[0] ? name : "(unnamed)" ) + "'";
	}

	// Format a float as an inline numeric literal for one of
	// `AddHairMaterial`'s IScalarPainter slots.  %.9g round-trips every
	// float exactly, and Job's own parser (ResolveScalarPainterArg)
	// reads it back with strtod.
	std::string scalar_literal( const float value )
	{
		char buffer[64];
		std::snprintf( buffer, sizeof( buffer ), "%.9g", double( value ) );
		return std::string( buffer );
	}

	std::string rgb_literal( const float value[3] )
	{
		char buffer[192];
		std::snprintf( buffer, sizeof( buffer ), "%.9g %.9g %.9g",
			double( value[0] ), double( value[1] ), double( value[2] ) );
		return std::string( buffer );
	}

	//! Suffix that turns a colour-painter name into the name of its
	//! hair-scalar wrapper.  The two live in DIFFERENT managers (an
	//! `IPainterManager` and an `IScalarPainterManager`), so the suffix
	//! is not needed to avoid a clash between them -- it is there so
	//! that the wrapper is unmistakably bridge-private and cannot be
	//! confused with, or collide with, a scalar painter some other code
	//! path registered under a plain name.  `::`-qualified derived names
	//! are this bridge's existing idiom (`<object>::hairgeom`).  The
	//! incoming painter name is itself unique -- it came out of the
	//! exporter's `_unique_name` / painter-registration path and has
	//! already been accepted by `IPainterManager::AddItem`, which
	//! refuses duplicates -- so the derived name is unique too.
	const char* const kHairScalarWrapperSuffix = "::hairscalar";

	//! Resolve one OPTIONAL v10 texture-driven IScalarPainter slot on a
	//! hair material to the string `IJob::AddHairMaterial` should be
	//! handed for it.
	//!
	//! `Job::AddHairMaterial` resolves every scalar slot by looking the
	//! string up in the job's IScalarPainterManager FIRST and only then
	//! parsing it as an inline number (Job.cpp's
	//! `ResolveOrDiagnoseScalar` / `ResolveScalarPainterArg`), so the
	//! job of this function is to get a suitable `IScalarPainter`
	//! registered under a name and return that name.
	//!
	//! The wrapper is `RISE_API_CreatePainterChannelScalarPainter`
	//! (`PainterChannelScalarPainter`), NOT the older
	//! `PainterToScalarAdapter`: it is the general, already-shipped
	//! "wrap a named colour painter as a named scalar painter" surface
	//! the scene language's `scalar_painter { painter <name> }` chunk is
	//! built on (ChunkParserRegistry.cpp, doc 88 P2.1/S3), it supports
	//! channel selection and an affine remap should this ever need them,
	//! and it carries the SAME post-colourspace caveat as the adapter.
	//! CHANNEL R (0), matching both that chunk's default channel and
	//! `PainterToScalarAdapter`'s fixed channel: the exporter registers
	//! these maps as non-colour data (`colorspace_is_data=True` ->
	//! linear), i.e. a single physical value replicated across the
	//! channels, so R is the value.  scale 1 / bias 0 -- the numeric
	//! remap the artist wants already lives in the image.
	//!
	//! CAVEAT, inherited from the wrapper and worth repeating: the value
	//! read is POST-colourspace, whatever the source painter was
	//! registered with.  For the data-linear maps the exporter sends
	//! that is the texel value verbatim, which is the intent.
	//!
	//! NON-FATAL throughout, matching this whole block: an empty field,
	//! an unresolvable name, or a failure to build/register the wrapper
	//! all return `fallbackLiteral` (the slot's numeric field, already
	//! formatted) so the material still registers with its constant
	//! value.
	std::string resolve_hair_scalar_slot(
		RISE::IJobPriv& job,
		const char* painterName,
		const char* slotLabel,
		const std::string& who,
		const std::string& fallbackLiteral,
		std::vector<std::string>& warnings
	)
	{
		if( !painterName || !painterName[0] ) {
			return fallbackLiteral;			// the common case: no texture bound
		}

		RISE::IPainterManager* pmgr = job.GetPainters();
		RISE::IScalarPainterManager* smgr = job.GetScalarPainters();
		RISE::IPainter* source = pmgr ? pmgr->GetItem( painterName ) : 0;

		if( !source || !smgr ) {
			record_warning( warnings,
				std::string( "RISE could not bind the texture named '" ) + painterName +
				"' to hair material " + who + "'s " + slotLabel +
				"; that one parameter falls back to its constant value." );
			return fallbackLiteral;
		}

		const std::string wrapperName = std::string( painterName ) + kHairScalarWrapperSuffix;

		// Two hair materials may legitimately share one texture painter
		// (a groom split across several Blender materials that all point
		// at the same roughness map).  The wrapper is fully determined by
		// the source painter plus the fixed channel/scale/bias, so the
		// second material reuses the first's rather than failing on
		// AddItem's duplicate-name refusal.
		if( !smgr->GetItem( wrapperName.c_str() ) ) {
			RISE::IScalarPainter* wrapper = 0;
			RISE::RISE_API_CreatePainterChannelScalarPainter(
				&wrapper, *source, 0, RISE::Scalar( 1.0 ), RISE::Scalar( 0.0 ) );
			if( !wrapper ) {
				record_warning( warnings,
					std::string( "RISE could not build a scalar view of texture '" ) + painterName +
					"' for hair material " + who + "'s " + slotLabel +
					"; that one parameter falls back to its constant value." );
				return fallbackLiteral;
			}

			// AddItem takes its OWN reference (GenericManager::AddItem
			// addrefs), so the local one is released either way -- the
			// same add-then-release pairing ChunkParserRegistry.cpp's
			// scalar_painter chunk uses.
			const bool added = smgr->AddItem( wrapper, wrapperName.c_str() );
			wrapper->release();
			if( added ) {
				rec::RecordChannelScalar( wrapperName, painterName, 0, 1.0, 0.0 );
			}

			if( !added ) {
				record_warning( warnings,
					std::string( "RISE could not register a scalar view of texture '" ) + painterName +
					"' for hair material " + who + "'s " + slotLabel +
					"; that one parameter falls back to its constant value." );
				return fallbackLiteral;
			}
		}

		return wrapperName;
	}

	//! Suffix for `resolve_material_scalar_slot`'s wrapper, the material
	//! (non-hair) sibling of `kHairScalarWrapperSuffix` immediately
	//! above -- same reasoning, different suffix so a colour painter
	//! shared between a hair material and a `sheen_roughness` texture
	//! (unusual, but not forbidden) gets two distinct, non-colliding
	//! IScalarPainter wrappers rather than one mis-scoped one.
	const char* const kMaterialScalarWrapperSuffix = "::matscalar";

	//! Resolve one OPTIONAL v12/v13 texture-driven IScalarPainter slot on
	//! a `rise_blender_material` to the string a `Job::Add*Material`
	//! scalar slot should be handed for it -- the material-path sibling
	//! of `resolve_hair_scalar_slot` above, same wrapper mechanism
	//! (`RISE_API_CreatePainterChannelScalarPainter`, channel R, scale 1,
	//! bias 0), but SILENT on failure rather than warning: unlike hair's
	//! `warnings` vector (a channel that reaches the artist through
	//! `RenderResult.warnings`), the surrounding non-hair material path
	//! has no such channel -- every other optional PBR slot in this file
	//! (`specular_factor`, `anisotropy_factor`, ...) already degrades to
	//! its literal default with no warning when unset or unresolvable,
	//! and this slot matches that existing convention rather than
	//! inventing a new one.
	//!
	//! `square` (default false, ABI v13 / DL-186 review P1): when true,
	//! the returned scalar painter reports `channelR(u,v)^2`, not the
	//! raw channel value -- for slots whose NUMERIC fallback is a
	//! PERCEPTUAL roughness the caller SQUARES into a GGX alpha before
	//! handing it here (`coat_roughness`), so the texture-driven branch
	//! must apply the identical per-texel conversion or a textured coat
	//! renders at up to 2x the intended alpha wherever the numeric and
	//! textured paths would otherwise agree (caught by review: reading
	//! back `CoatedBRDF::GetCoatRoughness()` for the authored value 0.5
	//! measured numeric alpha 0.25 against textured alpha 0.5 -- the
	//! square was silently skipped on the texture path only).  Squaring
	//! is layered onto the SAME shared channel-view wrapper (so two
	//! slots binding one texture, one squared and one not -- unusual,
	//! not forbidden -- each get their own correct result) via a
	//! `RISE_API_CreateMultiplyScalarPainter(view, view)` self-product,
	//! registered under a further-derived `::sq` name and cached the
	//! same way.
	std::string resolve_material_scalar_slot(
		RISE::IJobPriv& job,
		const char* painterName,
		const std::string& fallbackLiteral,
		const bool square
	)
	{
		if( !painterName || !painterName[0] ) {
			return fallbackLiteral;			// the common case: no texture bound
		}

		RISE::IPainterManager* pmgr = job.GetPainters();
		RISE::IScalarPainterManager* smgr = job.GetScalarPainters();
		RISE::IPainter* source = pmgr ? pmgr->GetItem( painterName ) : 0;

		if( !source || !smgr ) {
			return fallbackLiteral;
		}

		const std::string wrapperName = std::string( painterName ) + kMaterialScalarWrapperSuffix;

		// Two materials may legitimately share one texture painter (the
		// same roughness map on several fabric materials) -- reuse the
		// existing wrapper rather than failing on AddItem's duplicate-name
		// refusal, matching `resolve_hair_scalar_slot`'s own reuse rule.
		if( !smgr->GetItem( wrapperName.c_str() ) ) {
			RISE::IScalarPainter* wrapper = 0;
			RISE::RISE_API_CreatePainterChannelScalarPainter(
				&wrapper, *source, 0, RISE::Scalar( 1.0 ), RISE::Scalar( 0.0 ) );
			if( !wrapper ) {
				return fallbackLiteral;
			}

			const bool added = smgr->AddItem( wrapper, wrapperName.c_str() );
			wrapper->release();

			if( !added ) {
				return fallbackLiteral;
			}
			rec::RecordChannelScalar( wrapperName, painterName, 0, 1.0, 0.0 );
		}

		if( !square ) {
			return wrapperName;
		}

		const std::string squaredName = wrapperName + "::sq";
		if( !smgr->GetItem( squaredName.c_str() ) ) {
			RISE::IScalarPainter* view = smgr->GetItem( wrapperName.c_str() );
			if( !view ) {
				return fallbackLiteral;
			}
			RISE::IScalarPainter* squared = 0;
			RISE::RISE_API_CreateMultiplyScalarPainter( &squared, view, view );
			if( !squared ) {
				return fallbackLiteral;
			}

			const bool added = smgr->AddItem( squared, squaredName.c_str() );
			squared->release();

			if( !added ) {
				return fallbackLiteral;
			}
			rec::RecordMultiplyScalar( squaredName, wrapperName, wrapperName );
		}

		return squaredName;
	}

	// Pack the accumulated non-fatal warnings into the fixed result
	// buffer: newline separated, NUL terminated, and truncated with a
	// visible note rather than silently cut mid-sentence.  Factored out
	// of rise_blender_render_scene so it is reachable from a test
	// without driving a whole render.
	void pack_warnings( const std::vector<std::string>& warnings, char* out, const size_t capacity )
	{
		if( !out || capacity == 0 ) {
			return;
		}

		std::string joined;
		for( size_t i = 0; i < warnings.size(); ++i ) {
			if( !joined.empty() ) {
				joined += '\n';
			}
			joined += warnings[i];
		}

		const char* truncation_note = "\n(further warnings omitted; see the RISE log)";
		const size_t note_length = std::strlen( truncation_note );
		if( joined.size() >= capacity ) {
			// capacity-1 usable bytes, minus room for the note.  A
			// buffer too small to hold even the note degrades to a plain
			// snprintf truncation below.
			if( capacity > note_length + 1 ) {
				// Note: this resize() is a byte-count cut and can land
				// mid-codepoint if a warning contains multi-byte UTF-8
				// (e.g. a Blender object/material name with non-ASCII
				// characters) right at the boundary.  Not fixed up here:
				// the Python side decodes with errors="replace"
				// (bridge.py's `_decode_bridge_warnings`), which turns a
				// split sequence into a single U+FFFD instead of raising.
				joined.resize( capacity - 1 - note_length );
				joined += truncation_note;
			}
		}

		std::snprintf( out, capacity, "%s", joined.c_str() );
	}

	bool add_hair_material(
		RISE::IJobPriv& job,
		const rise_blender_hair_material& material,
		std::vector<std::string>& warnings
	)
	{
		if( !material.name || !material.name[0] ) {
			record_warning( warnings, "RISE skipped a hair material with no name." );
			return false;
		}

		const std::string who = quoted_name( material.name );

		// Non-finite values would reach AddHairMaterial as the literal
		// spellings "inf" / "nan", which its resolver rejects at the
		// string layer with a diagnostic that doesn't name Blender.
		// Catch them here so the artist gets a message about their
		// material instead.
		if( !std::isfinite( material.beta_m ) || !std::isfinite( material.beta_n ) ||
			!std::isfinite( material.alpha_degrees ) || !std::isfinite( material.ior ) )
		{
			record_warning( warnings,
				"RISE skipped hair material " + who +
				": one of beta_m / beta_n / alpha / ior is not a finite number." );
			return false;
		}

		std::string color       = "none";
		std::string sigma_a     = "none";
		std::string eumelanin   = "none";
		std::string pheomelanin = "none";

		switch( material.tier )
		{
		case RISE_BLENDER_HAIR_TIER_MELANIN:
		{
			if( !std::isfinite( material.eumelanin ) || !std::isfinite( material.pheomelanin ) ||
				material.eumelanin < 0.0f || material.pheomelanin < 0.0f )
			{
				record_warning( warnings,
					"RISE skipped hair material " + who +
					": eumelanin / pheomelanin must be finite and non-negative concentrations." );
				return false;
			}

			double eu = double( material.eumelanin );
			double ph = double( material.pheomelanin );
			if( material.apply_melanin_parity_rescale ) {
				eu *= kEumelaninBlenderParityScale;
				ph *= kPheomelaninBlenderParityScale;
			}
			eumelanin   = scalar_literal( float( eu ) );
			pheomelanin = scalar_literal( float( ph ) );
			break;
		}

		case RISE_BLENDER_HAIR_TIER_SIGMA_A:
		{
			if( !std::isfinite( material.sigma_a[0] ) || !std::isfinite( material.sigma_a[1] ) ||
				!std::isfinite( material.sigma_a[2] ) )
			{
				record_warning( warnings,
					"RISE skipped hair material " + who + ": sigma_a is not a finite RGB triple." );
				return false;
			}
			if( material.sigma_a[0] < 0.0f || material.sigma_a[1] < 0.0f || material.sigma_a[2] < 0.0f )
			{
				record_warning( warnings,
					"RISE skipped hair material " + who +
					": sigma_a must be non-negative absorption coefficients (a negative value would amplify energy)." );
				return false;
			}
			sigma_a = rgb_literal( material.sigma_a );
			break;
		}

		case RISE_BLENDER_HAIR_TIER_COLOR:
		{
			if( !material.color_painter_name || !material.color_painter_name[0] ) {
				record_warning( warnings,
					"RISE skipped hair material " + who +
					": the colour tier is selected but no colour painter is bound." );
				return false;
			}
			color = material.color_painter_name;
			break;
		}

		default:
			record_warning( warnings,
				"RISE skipped hair material " + who + ": unrecognised colour tier." );
			return false;
		}

		// v10: three of the shared scalar slots may be driven by a
		// texture instead of a number.  Each resolves to a registered
		// IScalarPainter NAME when a painter is bound and resolvable, and
		// to the numeric literal otherwise -- including on a name the job
		// cannot resolve, which warns but does not lose the material.
		// `alpha_degrees` has no texture form by design (Blender's
		// `Offset` socket is never texture-sampled by the exporter).
		const std::string beta_m = resolve_hair_scalar_slot(
			job, material.beta_m_texture_painter_name, "beta_m (Roughness)",
			who, scalar_literal( material.beta_m ), warnings );
		const std::string beta_n = resolve_hair_scalar_slot(
			job, material.beta_n_texture_painter_name, "beta_n (Radial Roughness)",
			who, scalar_literal( material.beta_n ), warnings );
		const std::string alpha  = scalar_literal( material.alpha_degrees );
		const std::string ior    = resolve_hair_scalar_slot(
			job, material.ior_texture_painter_name, "ior (IOR)",
			who, scalar_literal( material.ior ), warnings );

		if( !rec::AddHairMaterial( job,
			material.name,
			color.c_str(),
			sigma_a.c_str(),
			eumelanin.c_str(),
			pheomelanin.c_str(),
			beta_m.c_str(),
			beta_n.c_str(),
			alpha.c_str(),
			ior.c_str() ) )
		{
			// AddHairMaterial logged the specific reason (unknown
			// painter, tier-count violation, unparseable literal).
			record_warning( warnings,
				"RISE could not create hair material " + who +
				"; the groom(s) using it will not render (see the RISE log for the reason)." );
			return false;
		}

		return true;
	}

	bool add_hair_object(
		RISE::IJobPriv& job,
		const rise_blender_hair_object& object,
		std::vector<std::string>& warnings
	)
	{
		if( !object.name || !object.name[0] ) {
			record_warning( warnings, "RISE skipped a hair object with no name." );
			return false;
		}

		const std::string who = quoted_name( object.name );

		if( !object.file_path || !object.file_path[0] ) {
			record_warning( warnings, "RISE skipped hair object " + who + ": no .hair file path." );
			return false;
		}

		if( !object.material_name || !object.material_name[0] ) {
			record_warning( warnings, "RISE skipped hair object " + who + ": no hair material bound." );
			return false;
		}

		if( !std::isfinite( object.width_root_scale ) || object.width_root_scale <= 0.0f ||
			!std::isfinite( object.width_tip_scale ) || object.width_tip_scale <= 0.0f )
		{
			record_warning( warnings,
				"RISE skipped hair object " + who +
				": the width multipliers must be finite and greater than zero." );
			return false;
		}

		// Check the material BEFORE importing the file.  Two reasons:
		// a groom whose material failed cannot be placed anyway, and a
		// production `.hair` file is megabytes -- there is no sense
		// paying that read to then fail at AddObject and leave an
		// orphaned geometry registered under a name nothing references.
		if( !job.GetMaterials() || !job.GetMaterials()->GetItem( object.material_name ) ) {
			record_warning( warnings,
				"RISE skipped hair object " + who + ": its hair material '" +
				object.material_name + "' was not created (see the earlier warning for why)." );
			return false;
		}

		// The geometry is an internal registration, one per groom -- the
		// ABI carries no geometry name because a `.hair` file is written
		// per Curves object by the exporter, so there is nothing to
		// share.  Suffixed rather than reusing the object's own name
		// because objects and geometries live in different managers but
		// the same author-visible namespace in diagnostics.
		const std::string geometry_name = std::string( object.name ) + "::hairgeom";

		RISE::HairFileGroomDescriptor descriptor;
		descriptor.file = object.file_path;
		descriptor.widthRootScale = double( object.width_root_scale );
		descriptor.widthTipScale = double( object.width_tip_scale );

		const bool hair_added = job.AddHairGeometryFromFile( geometry_name.c_str(), descriptor );
		if( !hair_added ) {
			// HairFileLoader logged the specific reason: missing file,
			// bad magic, truncated arrays, counts over its caps, every
			// strand rejected.
			record_warning( warnings,
				"RISE could not import the .hair file for " + who + " ('" + object.file_path +
				"'); that groom will not render (see the RISE log for the reason)." );
			return false;
		}

		// Bind through the SAME object path a mesh takes -- transform
		// convention, visibility and shadow flags included -- rather
		// than a parallel implementation that could drift from it.
		rise_blender_object bound;
		std::memset( &bound, 0, sizeof( bound ) );
		bound.name = object.name;
		bound.geometry_name = geometry_name.c_str();
		bound.material_name = object.material_name;
		std::memcpy( bound.transform, object.transform, sizeof( bound.transform ) );
		bound.casts_shadows = object.casts_shadows;
		bound.receives_shadows = object.receives_shadows;
		bound.visible = object.visible;
		bound.modifier_name = 0;
		bound.interior_medium_name = 0;
		// Default Blender object color (1,1,1,1) for hair grooms.
		bound.object_color[0] = 1.0f;
		bound.object_color[1] = 1.0f;
		bound.object_color[2] = 1.0f;
		bound.object_color[3] = 1.0f;

		char object_error[512];
		object_error[0] = 0;
		if( !add_object( job, bound, object_error, sizeof( object_error ) ) ) {
			// The geometry above registered successfully; add_object
			// failing (e.g. a duplicate object name) must not leave it
			// behind under a name nothing references.
			job.RemoveGeometry( geometry_name.c_str() );
			record_warning( warnings,
				"RISE could not place hair object " + who + " (material '" + object.material_name +
				"'): " + ( object_error[0] ? object_error : "unknown error" ) + "." );
			return false;
		}
		if( object.visible != 0 ) {	// RecordObject leaves a hidden object out of the export
			rec::RecordHairGeometry( geometry_name.c_str(), object.file_path, descriptor.widthRootScale, descriptor.widthTipScale, object.name );
		}

		return true;
	}

	bool add_light(
		RISE::IJobPriv& job,
		const rise_blender_light& light,
		char* error_message,
		const size_t error_message_size
	)
	{
		if( !light.name ) {
			write_error( error_message, error_message_size, "Encountered a light with no name" );
			return false;
		}

		// Blender's light.color is linear Rec.709 -- which is exactly
		// what Job::Add*Light take when handed "Rec709RGB_Linear".
		double color[3];
		blender_light_color( light.color, color );
		const char* const kLinear = "Rec709RGB_Linear";

		switch( light.type )
		{
		case RISE_BLENDER_LIGHT_POINT:
		case RISE_BLENDER_LIGHT_AREA:
		{
			double position[3] = { light.position[0], light.position[1], light.position[2] };
			if( !rec::AddPointOmniLight( job, light.name, light.intensity, color, kLinear, position, false ) ) {
				write_error( error_message, error_message_size, "Failed to add a point light" );
				return false;
			}
			return true;
		}
		case RISE_BLENDER_LIGHT_SPOT:
		{
			double position[3] = { light.position[0], light.position[1], light.position[2] };
			double direction[3] = { light.direction[0], light.direction[1], light.direction[2] };
			normalize3( direction );
			double focus[3] = {
				position[0] + direction[0],
				position[1] + direction[1],
				position[2] + direction[2]
			};
			const double outer_angle = clamp_value<float>( light.spot_size, 0.0f, float( kPi ) );
			const double inner_angle = outer_angle * ( 1.0 - clamp_value<float>( light.spot_blend, 0.0f, 1.0f ) );
			if( !rec::AddPointSpotLight( job, light.name, light.intensity, color, kLinear, focus, inner_angle, outer_angle, position, false ) ) {
				write_error( error_message, error_message_size, "Failed to add a spot light" );
				return false;
			}
			return true;
		}
		case RISE_BLENDER_LIGHT_SUN:
		{
			double direction[3] = { -light.direction[0], -light.direction[1], -light.direction[2] };
			normalize3( direction );
			if( !rec::AddDirectionalLight( job, light.name, light.intensity, color, kLinear, direction ) ) {
				write_error( error_message, error_message_size, "Failed to add a directional light" );
				return false;
			}
			return true;
		}
		case RISE_BLENDER_LIGHT_AMBIENT:
		default:
			if( !rec::AddAmbientLight( job, light.name, light.intensity, color, kLinear ) ) {
				write_error( error_message, error_message_size, "Failed to add an ambient light" );
				return false;
			}
			return true;
		}
	}

	bool create_phase_function(
		const rise_blender_medium& medium,
		RISE::IPhaseFunction** phase,
		char* error_message,
		const size_t error_message_size
	)
	{
		if( !phase ) {
			write_error( error_message, error_message_size, "Invalid phase function output" );
			return false;
		}

		(*phase) = 0;
		switch( medium.phase_type )
		{
		case RISE_BLENDER_PHASE_HG:
			if( !RISE::RISE_API_CreateHenyeyGreensteinPhaseFunction( phase, clamp_value<double>( medium.phase_g, -0.99, 0.99 ) ) ) {
				write_error( error_message, error_message_size, "Failed to create a Henyey-Greenstein phase function" );
				return false;
			}
			return true;

		case RISE_BLENDER_PHASE_ISOTROPIC:
		default:
			if( !RISE::RISE_API_CreateIsotropicPhaseFunction( phase ) ) {
				write_error( error_message, error_message_size, "Failed to create an isotropic phase function" );
				return false;
			}
			return true;
		}
	}

	bool create_homogeneous_medium(
		const rise_blender_medium& medium,
		const RISE::IMedium** out_medium,
		char* error_message,
		const size_t error_message_size
	)
	{
		if( !out_medium || !medium.name ) {
			write_error( error_message, error_message_size, "Encountered an invalid homogeneous medium payload" );
			return false;
		}

		RISE::IPhaseFunction* phase = 0;
		if( !create_phase_function( medium, &phase, error_message, error_message_size ) ) {
			return false;
		}

		RISE::IMedium* created_medium = 0;
		const RISE::RISEPel sigma_a( medium.sigma_a[0], medium.sigma_a[1], medium.sigma_a[2] );
		const RISE::RISEPel sigma_s( medium.sigma_s[0], medium.sigma_s[1], medium.sigma_s[2] );
		const RISE::RISEPel emission( medium.emission[0], medium.emission[1], medium.emission[2] );

		const bool has_emission = color_non_zero( medium.emission );
		const bool ok = has_emission ?
			RISE::RISE_API_CreateHomogeneousMediumWithEmission( &created_medium, sigma_a, sigma_s, emission, *phase ) :
			RISE::RISE_API_CreateHomogeneousMedium( &created_medium, sigma_a, sigma_s, *phase );
		RISE::safe_release( phase );

		if( !ok || !created_medium ) {
			write_error( error_message, error_message_size, "Failed to create a homogeneous medium" );
			return false;
		}
		rec::RecordHomogeneousMedium( medium );

		(*out_medium) = created_medium;
		return true;
	}

	bool create_heterogeneous_medium(
		const rise_blender_medium& medium,
		const rise_blender_render_settings& settings,
		VolumeCacheGuard& cache_guard,
		const RISE::IMedium** out_medium,
		char* error_message,
		const size_t error_message_size
	)
	{
		if( !out_medium || !medium.name ) {
			write_error( error_message, error_message_size, "Encountered an invalid heterogeneous medium payload" );
			return false;
		}

#ifndef RISE_BLENDER_ENABLE_OPENVDB
		(void)settings;
		(void)cache_guard;
		(void)medium;
		write_error( error_message, error_message_size, "This bridge build does not include OpenVDB support for Blender volume objects" );
		return false;
#else
		SliceStackInfo stack_info;
		if( !create_vdb_slice_stack(
			medium.source_filepath,
			medium.source_grid_name,
			settings.temporary_directory,
			stack_info,
			error_message,
			error_message_size ) )
		{
			return false;
		}

		cache_guard.directories.push_back( stack_info.directory );

		RISE::IPhaseFunction* phase = 0;
		if( !create_phase_function( medium, &phase, error_message, error_message_size ) ) {
			return false;
		}

		const double density_scale = stack_info.density_scale;
		const RISE::RISEPel sigma_a(
			medium.sigma_a[0] * density_scale,
			medium.sigma_a[1] * density_scale,
			medium.sigma_a[2] * density_scale );
		const RISE::RISEPel sigma_s(
			medium.sigma_s[0] * density_scale,
			medium.sigma_s[1] * density_scale,
			medium.sigma_s[2] * density_scale );
		const RISE::RISEPel emission(
			medium.emission[0] * density_scale,
			medium.emission[1] * density_scale,
			medium.emission[2] * density_scale );
		const RISE::Point3 bbox_min( medium.bbox_min[0], medium.bbox_min[1], medium.bbox_min[2] );
		const RISE::Point3 bbox_max( medium.bbox_max[0], medium.bbox_max[1], medium.bbox_max[2] );

		RISE::IMedium* created_medium = 0;
		const bool has_emission = color_non_zero( medium.emission );
		const bool ok = has_emission ?
			RISE::RISE_API_CreateHeterogeneousMediumWithEmission(
				&created_medium,
				sigma_a,
				sigma_s,
				emission,
				*phase,
				stack_info.file_pattern.c_str(),
				stack_info.width,
				stack_info.height,
				stack_info.start_z,
				stack_info.end_z,
				't',
				bbox_min,
				bbox_max ) :
			RISE::RISE_API_CreateHeterogeneousMedium(
				&created_medium,
				sigma_a,
				sigma_s,
				*phase,
				stack_info.file_pattern.c_str(),
				stack_info.width,
				stack_info.height,
				stack_info.start_z,
				stack_info.end_z,
				't',
				bbox_min,
				bbox_max );
		RISE::safe_release( phase );

		if( !ok || !created_medium ) {
			write_error( error_message, error_message_size, "Failed to create a heterogeneous medium" );
			return false;
		}
		{
			const double a[3] = { sigma_a[0], sigma_a[1], sigma_a[2] };
			const double sc[3] = { sigma_s[0], sigma_s[1], sigma_s[2] };
			const double em[3] = { emission[0], emission[1], emission[2] };
			rec::RecordHeterogeneousMedium( medium, stack_info, a, sc, em );
		}

		(*out_medium) = created_medium;
		return true;
#endif
	}

	bool add_volume_boundary_object(
		RISE::IJobPriv& job,
		const rise_blender_medium& medium,
		const RISE::IMedium& medium_instance,
		char* error_message,
		const size_t error_message_size
	)
	{
		const double width = std::max( double( medium.bbox_max[0] - medium.bbox_min[0] ), 1e-6 );
		const double height = std::max( double( medium.bbox_max[1] - medium.bbox_min[1] ), 1e-6 );
		const double depth = std::max( double( medium.bbox_max[2] - medium.bbox_min[2] ), 1e-6 );
		const double center[3] = {
			( medium.bbox_min[0] + medium.bbox_max[0] ) * 0.5,
			( medium.bbox_min[1] + medium.bbox_max[1] ) * 0.5,
			( medium.bbox_min[2] + medium.bbox_max[2] ) * 0.5
		};
		double zero[3] = { 0.0, 0.0, 0.0 };
		double one[3] = { 1.0, 1.0, 1.0 };
		const std::string geometry_name = std::string( medium.name ) + "::boundary_geom";
		const std::string object_name = std::string( medium.name ) + "::boundary_obj";
		const std::string material_name = std::string( medium.name ) + "::boundary_mat";

		if( !rec::AddBoxGeometry( job, geometry_name.c_str(), width, height, depth ) ) {
			write_error( error_message, error_message_size, "Failed to create the heterogeneous volume boundary geometry" );
			return false;
		}

		// The box is a pure medium boundary: a null_boundary_material (rays
		// cross it unchanged; only the enclosure -- and so the active medium
		// -- changes).  NOT "none" / no material, which TERMINATES paths:
		// the volume would render as an opaque black box.  It casts no
		// shadow of its own: the shadow walk attenuates through the medium
		// (an opaque shadow test would black out everything behind it).
		if( !rec::AddNullBoundaryMaterial( job, material_name.c_str() ) ) {
			write_error( error_message, error_message_size, "Failed to create the heterogeneous volume boundary material" );
			return false;
		}

		RISE::RadianceMapConfig volume_object_radiance_map;

		if( !job.AddObject(
			object_name.c_str(),
			geometry_name.c_str(),
			material_name.c_str(),
			0,
			0,
			volume_object_radiance_map,
			center,
			zero,
			one,
			false,
			true ) )
		{
			write_error( error_message, error_message_size, "Failed to create the heterogeneous volume boundary object" );
			return false;
		}

		RISE::IObjectPriv* object = job.GetObjects()->GetItem( object_name.c_str() );
		if( !object || !object->AssignInteriorMedium( medium_instance ) ) {
			write_error( error_message, error_message_size, "Failed to assign the heterogeneous interior medium to its boundary object" );
			return false;
		}
		rec::RecordPositionedObject( object_name.c_str(), geometry_name.c_str(), material_name.c_str(), center, false );
		rec::RecordInteriorMedium( object_name.c_str(), medium.name );

		return true;
	}

	bool create_and_assign_media(
		RISE::IJobPriv& job,
		const rise_blender_scene& scene,
		const rise_blender_render_settings& settings,
		VolumeCacheGuard& cache_guard,
		char* error_message,
		const size_t error_message_size
	)
	{
		// Every exit -- the refusals and failures included -- releases the
		// references this function took (the job keeps its own).
		struct MediaRefs {
			std::map<std::string, const RISE::IMedium*> map;
			~MediaRefs() {
				for( auto& entry : map ) {
					RISE::IMedium* medium = const_cast<RISE::IMedium*>( entry.second );
					RISE::safe_release( medium );
				}
			}
		} refs;
		std::map<std::string, const RISE::IMedium*>& media = refs.map;

		for( uint32_t i = 0; i < scene.num_mediums; ++i ) {
			const rise_blender_medium& medium = scene.mediums[i];
			if( !medium.name || !medium.name[0] ) {
				write_error( error_message, error_message_size, "Encountered a participating medium with no name" );
				return false;
			}
			// A repeated name is ambiguous to every reference (and an export
			// would write two chunks the load refuses): a hard error, as for
			// every other RISE entity.
			if( media.count( medium.name ) ) {
				const std::string message = std::string( "Two participating media share the name '" ) + medium.name + "'";
				write_error( error_message, error_message_size, message.c_str() );
				return false;
			}

			const RISE::IMedium* created_medium = 0;
			bool ok = false;
			switch( medium.kind )
			{
			case RISE_BLENDER_MEDIUM_HOMOGENEOUS:
				ok = create_homogeneous_medium( medium, &created_medium, error_message, error_message_size );
				break;
			case RISE_BLENDER_MEDIUM_HETEROGENEOUS_VDB:
				ok = create_heterogeneous_medium( medium, settings, cache_guard, &created_medium, error_message, error_message_size );
				break;
			default:
				write_error( error_message, error_message_size, "Encountered an unsupported medium type" );
				return false;
			}

			if( !ok || !created_medium ) {
				return false;
			}

			media[medium.name] = created_medium;

			if( medium.kind == RISE_BLENDER_MEDIUM_HETEROGENEOUS_VDB ) {
				if( !add_volume_boundary_object( job, medium, *created_medium, error_message, error_message_size ) ) {
					return false;
				}
			}
		}

		if( scene.global_medium_name && scene.global_medium_name[0] ) {
			std::map<std::string, const RISE::IMedium*>::const_iterator found = media.find( scene.global_medium_name );
			if( found == media.end() ) {
				write_error( error_message, error_message_size, "The scene references a missing global medium" );
				return false;
			}
			job.GetScene()->SetGlobalMedium( found->second );
			rec::RecordGlobalMedium( scene.global_medium_name );
		}

		for( uint32_t i = 0; i < scene.num_objects; ++i ) {
			const rise_blender_object& object = scene.objects[i];
			if( !object.interior_medium_name || !object.interior_medium_name[0] ) {
				continue;
			}

			std::map<std::string, const RISE::IMedium*>::const_iterator found = media.find( object.interior_medium_name );
			if( found == media.end() ) {
				write_error( error_message, error_message_size, "An object references a missing interior medium" );
				return false;
			}

			// The containment rule (Object::AssignInteriorMedium for a render,
			// Job::SetObjectInteriorMedium for a scene load): a mix material
			// cannot host an interior medium.  Checked here first so the
			// render and the export both fail with the reason.
			for( uint32_t m = 0; m < scene.num_materials; ++m ) {
				const rise_blender_material& mat = scene.materials[m];
				if( mat.model == RISE_BLENDER_MATERIAL_MIX && mat.name && object.material_name &&
					std::strcmp( mat.name, object.material_name ) == 0 )
				{
					const std::string message = std::string( "Object '" ) + object.name +
						"' uses a mix material and cannot host an interior medium";
					write_error( error_message, error_message_size, message.c_str() );
					return false;
				}
			}
			RISE::IObjectPriv* rise_object = job.GetObjects()->GetItem( object.name );
			if( !rise_object || !rise_object->AssignInteriorMedium( *( found->second ) ) ) {
				write_error( error_message, error_message_size, "Failed to assign an interior medium to an object" );
				return false;
			}
			rec::RecordInteriorMedium( object.name, object.interior_medium_name );
		}

		return true;
	}

	bool configure_shader( RISE::IJobPriv& job, const rise_blender_render_settings& settings, char* error_message, const size_t error_message_size )
	{
		// SetPathTracingPelRasterizer bypasses the shader-op chain
		// (the path tracer integrator owns shading), so the named
		// shader is only consulted by the legacy direct path.  We
		// always register a default 4-op stack so the same name
		// resolves for both modes.
		(void)settings;

		const char* shader_ops[4] = {
			"DefaultDirectLighting",
			"DefaultEmission",
			"DefaultReflection",
			"DefaultRefraction"
		};

		if( !rec::AddStandardShader( job, kShaderName, 4, shader_ops ) ) {
			write_error( error_message, error_message_size, "Failed to assemble the RISE shader stack" );
			return false;
		}

		return true;
	}

	void build_sms_config( const rise_blender_render_settings& settings, RISE::SMSConfig& sms_config )
	{
		sms_config.enabled = settings.sms_enabled != 0;
		sms_config.maxIterations = std::max<uint32_t>( settings.sms_max_iterations, 1u );
		sms_config.threshold = settings.sms_threshold > 0.0f ? settings.sms_threshold : 1e-5;
		sms_config.maxChainDepth = std::max<uint32_t>( settings.sms_max_chain_depth, 1u );
		sms_config.biased = settings.sms_biased != 0;
		sms_config.bernoulliTrials = std::max<uint32_t>( settings.sms_bernoulli_trials, 1u );
		sms_config.multiTrials = std::max<uint32_t>( settings.sms_multi_trials, 1u );
		sms_config.photonCount = settings.sms_photon_count;
		sms_config.maxPhotonSeedsPerShadingPoint = settings.sms_max_photon_seeds;
		sms_config.twoStage = settings.sms_two_stage != 0;
		sms_config.useLevenbergMarquardt = settings.sms_use_levenberg_marquardt != 0;
		sms_config.seedingMode = sms_seeding_mode_from_int( settings.sms_seeding_mode );
		sms_config.targetBounces = settings.sms_target_bounces;
		sms_config.extended = settings.sms_extended != 0;
	}

	void build_path_guiding_config( const rise_blender_render_settings& settings, RISE::PathGuidingConfig& guiding_config )
	{
		guiding_config.enabled = settings.path_guiding_enabled != 0;
		guiding_config.trainingIterations = std::max<uint32_t>( settings.path_guiding_training_iterations, 1u );
		guiding_config.trainingSPP = std::max<uint32_t>( settings.path_guiding_training_spp, 1u );
		guiding_config.combineTrainingIterations = settings.path_guiding_combine_training != 0;
		guiding_config.online = settings.path_guiding_online != 0;
		guiding_config.warmupIterations = settings.path_guiding_warmup_iterations;
		guiding_config.alpha = clamp_value<double>( settings.path_guiding_alpha, 0.0, 1.0 );
		guiding_config.learnedAlpha = settings.path_guiding_learned_alpha != 0;
		guiding_config.maxGuidingDepth = settings.path_guiding_max_depth;
		guiding_config.maxLightGuidingDepth = settings.path_guiding_max_light_depth;
		guiding_config.samplingType = guiding_sampling_type_from_int( settings.path_guiding_sampling_type );
		guiding_config.risCandidates = std::max<uint32_t>( settings.path_guiding_ris_candidates, 2u );
		guiding_config.completePathGuiding = false;
		guiding_config.completePathStrategySelection = false;
		guiding_config.completePathStrategySamples = 2;
	}

	void build_adaptive_config( const rise_blender_render_settings& settings, RISE::AdaptiveSamplingConfig& adaptive_config )
	{
		adaptive_config.maxSamples = settings.adaptive_max_samples > 0 ?
			std::max<uint32_t>( settings.adaptive_max_samples, std::max<uint32_t>( settings.pixel_samples, 1u ) ) :
			0u;
		adaptive_config.threshold = settings.adaptive_threshold > 0.0f ? settings.adaptive_threshold : 0.01f;
		adaptive_config.showMap = settings.adaptive_show_map != 0 && adaptive_config.maxSamples > 0;
	}

	void build_stability_config( const rise_blender_render_settings& settings, RISE::StabilityConfig& stability_config )
	{
		stability_config.directClamp = std::max( 0.0f, settings.stability_direct_clamp );
		stability_config.indirectClamp = std::max( 0.0f, settings.stability_indirect_clamp );
		stability_config.filterGlossy = std::max( 0.0f, settings.stability_filter_glossy );
		stability_config.rrMinDepth = settings.stability_rr_min_depth;
		stability_config.rrThreshold = std::max( 0.0f, settings.stability_rr_threshold );
		stability_config.maxDiffuseBounce = bounce_limit_from_ui( settings.stability_max_diffuse_bounce );
		stability_config.maxGlossyBounce = bounce_limit_from_ui( settings.stability_max_glossy_bounce );
		stability_config.maxTransmissionBounce = bounce_limit_from_ui( settings.stability_max_transmission_bounce );
		stability_config.maxTranslucentBounce = bounce_limit_from_ui( settings.stability_max_translucent_bounce );
		stability_config.maxVolumeBounce = bounce_limit_from_ui( settings.stability_max_volume_bounce );
		stability_config.useLightBVH = settings.stability_use_light_bvh != 0;
		stability_config.optimalMIS = settings.stability_optimal_mis != 0;
		stability_config.optimalMISTrainingIterations = std::max<uint32_t>( settings.stability_optimal_mis_training_iterations, 1u );
		stability_config.optimalMISTileSize = std::max<uint32_t>( settings.stability_optimal_mis_tile_size, 1u );
	}

	void build_progressive_config( const rise_blender_render_settings& settings, RISE::ProgressiveConfig& progressive_config )
	{
		progressive_config.enabled = settings.progressive_enabled != 0;
		progressive_config.samplesPerPass = std::max<uint32_t>( settings.progressive_samples_per_pass, 1u );
	}

	void build_pixel_filter_config(
		const rise_blender_render_settings& settings,
		RISE::PixelFilterConfig& pixel_filter_config
	)
	{
		// Default everything to the RISE-internal defaults (width=1,
		// height=1, paramA=0, paramB=0) — each branch overrides what
		// it cares about.  Mirrors the scene-language parser at
		// src/Library/Job.cpp:5850+.
		const double width = settings.pixel_filter_width > 0.0f ? settings.pixel_filter_width : 1.5;
		const double paramA = settings.pixel_filter_param_a;
		const double paramB = settings.pixel_filter_param_b;
		pixel_filter_config.width = width;
		pixel_filter_config.height = width;
		pixel_filter_config.paramA = paramA;
		pixel_filter_config.paramB = paramB;

		switch( settings.pixel_filter )
		{
		case RISE_BLENDER_PIXEL_FILTER_NONE:
			pixel_filter_config.filter = "none";
			break;
		case RISE_BLENDER_PIXEL_FILTER_BOX:
			pixel_filter_config.filter = "box";
			break;
		case RISE_BLENDER_PIXEL_FILTER_TENT:
			pixel_filter_config.filter = "tent";
			break;
		case RISE_BLENDER_PIXEL_FILTER_GAUSSIAN:
			// Gaussian takes paramA = width, paramB = alpha (decay).
			// Default alpha 2.0 matches the typical Mitsuba / PBRT default.
			pixel_filter_config.filter = "gaussian";
			pixel_filter_config.paramA = width;
			pixel_filter_config.paramB = paramB > 0.0 ? paramB : 2.0;
			break;
		case RISE_BLENDER_PIXEL_FILTER_MITCHELL:
			// Mitchell-Netravali B+C standard: B = C = 1/3.
			pixel_filter_config.filter = "mitchell-netravali";
			pixel_filter_config.paramA = paramA > 0.0 ? paramA : 1.0 / 3.0;
			pixel_filter_config.paramB = paramB > 0.0 ? paramB : 1.0 / 3.0;
			break;
		case RISE_BLENDER_PIXEL_FILTER_CATMULL_ROM:
			pixel_filter_config.filter = "catmull-rom";
			break;
		case RISE_BLENDER_PIXEL_FILTER_CUBIC_BSPLINE:
			pixel_filter_config.filter = "cubic_bspline";
			break;
		case RISE_BLENDER_PIXEL_FILTER_BLACKMAN:
			pixel_filter_config.filter = "windowed_sinc_blackman";
			break;
		default:
			pixel_filter_config.filter = "gaussian";
			pixel_filter_config.paramA = width;
			pixel_filter_config.paramB = 2.0;
			break;
		}
	}

	void build_radiance_map_config(
		const rise_blender_scene& scene,
		RISE::RadianceMapConfig& radiance_map_config
	)
	{
		if( !scene.world_radiance_painter_name || !scene.world_radiance_painter_name[0] ) {
			return;
		}
		// Honour Background.Strength=0 (user explicitly disabled the
		// world).  A zero scale produces a zero-radiance IBL, which
		// matches Cycles' "world off" semantics.  The earlier
		// `scale > 0 ? scale : 1.0` fallback silently turned the IBL
		// back on at full strength, masking real "no geometry hit"
		// bugs and producing a grey-everywhere render when the user
		// expected pitch black.
		radiance_map_config.name = RISE::String( scene.world_radiance_painter_name );
		radiance_map_config.scale = std::max( 0.0f, scene.world_radiance_scale );
		radiance_map_config.orientation[0] = scene.world_radiance_orientation[0];
		radiance_map_config.orientation[1] = scene.world_radiance_orientation[1];
		radiance_map_config.orientation[2] = scene.world_radiance_orientation[2];
		radiance_map_config.isBackground = scene.world_radiance_is_background != 0;
	}

	//! Records the rasterizer chunk configure_rasterizer just installed.
	//! Every shared parameter group is offered and the chunk's own
	//! descriptor keeps what that rasterizer accepts (ChunkText::Lenient),
	//! warning when a dropped value is not the default.
	struct RasterizerRecord
	{
		const char* keyword;
		uint32_t pixel_samples, light_samples, max_recursion, eye_depth, light_depth;
		bool pixelpel, bidir, vcm, mlt, autoDispatch;
		uint32_t mlt_bootstrap, mlt_chains, mlt_mutations;
		double mlt_large_step;
		bool vc, vm;
	};

	void record_rasterizer(
		const RasterizerRecord& rr,
		const rise_blender_render_settings& settings,
		const RISE::SMSConfig& sms,
		const RISE::PathGuidingConfig& guiding,
		const RISE::AdaptiveSamplingConfig& adaptive,
		const RISE::StabilityConfig& stability,
		const RISE::ProgressiveConfig& progressive,
		const RISE::PixelFilterConfig& filter,
		const RISE::RadianceMapConfig& radiance )
	{
		SceneTextRecorder* r = rec::Active();
		if( !r ) {
			return;
		}
		static const char* const kQuality[] = { "auto", "high", "balanced", "fast" };
		static const char* const kDevice[] = { "auto", "cpu", "gpu" };
		ChunkText c( *r, rr.keyword );
		c.Lenient();
		if( !rr.mlt ) {
			c.UInt( "samples", rr.pixel_samples );
		}
		c.Ref( "defaultshader", kShaderName ).Bool( "show_luminaires", settings.show_lights != 0 )
			.Bool( "oidn_denoise", settings.oidn_denoise != 0 )
			.Str( "oidn_quality", kQuality[settings.oidn_quality <= 3 ? settings.oidn_quality : 0] )
			.Str( "oidn_device", kDevice[settings.oidn_device <= 2 ? settings.oidn_device : 0] )
			.Str( "oidn_prefilter", settings.oidn_prefilter == 1 ? "accurate" : "fast" );
		if( rr.pixelpel ) {
			c.UInt( "max_recursion", rr.max_recursion ).UInt( "lum_samples", rr.light_samples ).Num( "luminary_sampler_param", 0.0 );
		}
		if( rr.bidir || rr.mlt ) {
			c.UInt( "max_eye_depth", rr.eye_depth ).UInt( "max_light_depth", rr.light_depth );
		}
		if( rr.vcm ) {
			c.Num( "merge_radius", settings.vcm_merge_radius ).Bool( "vc_enabled", rr.vc ).Bool( "vm_enabled", rr.vm );
		}
		if( rr.mlt ) {
			c.UInt( "bootstrap_samples", rr.mlt_bootstrap ).UInt( "chains", rr.mlt_chains )
				.UInt( "mutations_per_pixel", rr.mlt_mutations ).Num( "large_step_prob", rr.mlt_large_step );
		}
		if( rr.autoDispatch ) {
			c.Str( "integrator", "auto" ).Bool( "probe", true );
		}
		if( !rr.mlt && !( radiance.name == "none" ) && radiance.name.size() ) {
			const double orient[3] = { radiance.orientation[0], radiance.orientation[1], radiance.orientation[2] };
			c.Ref( "radiance_map", radiance.name.c_str() ).Num( "radiance_scale", radiance.scale )
				.Str( "radiance_orient", rec::DegreesVec( orient ) ).Bool( "radiance_background", radiance.isBackground );
		}
		c.Str( "pixel_filter", filter.filter.c_str() ).Num( "pixel_filter_width", filter.width )
			.Num( "pixel_filter_height", filter.height ).Num( "pixel_filter_paramA", filter.paramA )
			.Num( "pixel_filter_paramB", filter.paramB );
		// MLT is built without an adaptive or progressive config
		// (SetMLTRasterizer takes neither), so those settings never reach
		// its render: nothing to record, nothing to warn about.
		if( !rr.mlt ) {
			c.UInt( "adaptive_max_samples", adaptive.maxSamples ).Num( "adaptive_threshold", adaptive.threshold )
				.Bool( "show_adaptive_map", adaptive.showMap );
		}
		c.Num( "direct_clamp", stability.directClamp ).Num( "indirect_clamp", stability.indirectClamp )
			.Num( "filter_glossy", stability.filterGlossy ).UInt( "rr_min_depth", stability.rrMinDepth )
			.Num( "rr_threshold", stability.rrThreshold )
			.UInt( "max_diffuse_bounce", stability.maxDiffuseBounce ).UInt( "max_glossy_bounce", stability.maxGlossyBounce )
			.UInt( "max_transmission_bounce", stability.maxTransmissionBounce )
			.UInt( "max_translucent_bounce", stability.maxTranslucentBounce )
			.UInt( "max_volume_bounce", stability.maxVolumeBounce ).Bool( "light_bvh", stability.useLightBVH )
			.Bool( "optimal_mis", stability.optimalMIS );
		// Sub-settings of a feature that is off are irrelevant to the image,
		// so they are only offered (and only warned about) when it is on.
		if( stability.optimalMIS ) {
			c.UInt( "optimal_mis_training_iterations", stability.optimalMISTrainingIterations )
				.UInt( "optimal_mis_tile_size", stability.optimalMISTileSize );
		}
		if( !rr.mlt ) {
			c.Bool( "progressive_rendering", progressive.enabled ).UInt( "progressive_samples_per_pass", progressive.samplesPerPass );
		}
		const bool spectral_pt = std::strcmp( rr.keyword, "pathtracing_spectral_rasterizer" ) == 0;
		if( ( std::strcmp( rr.keyword, "pathtracing_pel_rasterizer" ) == 0 || spectral_pt ) && sms.enabled ) {
			c.Bool( "sms_enabled", sms.enabled ).UInt( "sms_max_iterations", sms.maxIterations ).Num( "sms_threshold", sms.threshold )
				.UInt( "sms_max_chain_depth", sms.maxChainDepth ).Bool( "sms_biased", sms.biased )
				.UInt( "sms_bernoulli_trials", sms.bernoulliTrials ).UInt( "sms_multi_trials", sms.multiTrials )
				.UInt( "sms_photon_count", sms.photonCount ).Bool( "sms_two_stage", sms.twoStage )
				.Str( "sms_seeding", sms.seedingMode == RISE::SMSSeedingMode::Uniform ? "uniform" : "snell" )
				.UInt( "sms_target_bounces", sms.targetBounces ).Bool( "sms_extended", sms.extended );
			const RISE::SMSConfig defaults;
			if( sms.maxPhotonSeedsPerShadingPoint != defaults.maxPhotonSeedsPerShadingPoint ||
				sms.useLevenbergMarquardt != defaults.useLevenbergMarquardt )
			{
				r->Warn( "SMS photon-seed and Levenberg-Marquardt settings have no .RISEscene parameter; the exported scene uses their defaults." );
			}
		}
		const bool auto_spectral = std::strcmp( rr.keyword, "auto_spectral_rasterizer" ) == 0;
		if( !spectral_pt && !auto_spectral && !rr.mlt && guiding.enabled ) {
			c.Bool( "pathguiding", guiding.enabled ).UInt( "pathguiding_iterations", guiding.trainingIterations )
				.UInt( "pathguiding_spp", guiding.trainingSPP ).Bool( "pathguiding_combine_training", guiding.combineTrainingIterations )
				.Bool( "pathguiding_online", guiding.online ).UInt( "pathguiding_warmup_iterations", guiding.warmupIterations )
				.Num( "pathguiding_alpha", guiding.alpha ).Bool( "pathguiding_learned_alpha", guiding.learnedAlpha )
				.UInt( "pathguiding_max_depth", guiding.maxGuidingDepth ).UInt( "pathguiding_light_max_depth", guiding.maxLightGuidingDepth )
				.Str( "pathguiding_sampling_type", guiding.samplingType == RISE::eGuidingRIS ? "ris" : "OneSampleMIS" )
				.UInt( "pathguiding_ris_candidates", guiding.risCandidates );
		}
		if( settings.use_region != 0 ) {
			r->Warn( "Render region (Crop to Render Region) is a render-time option; the exported scene renders the full frame." );
		}
		if( settings.film_transparent != 0 ) {
			r->Warn( "Transparent film is a render-time option with no .RISEscene equivalent; the exported scene renders an "
				"opaque background (the world is still hidden from camera rays)." );
		}
		c.Commit();
	}

	bool configure_rasterizer(
		RISE::IJobPriv& job,
		const rise_blender_render_settings& settings,
		const rise_blender_scene& scene,
		char* error_message,
		const size_t error_message_size
	)
	{
		if( settings.oidn_denoise ) {
#ifndef RISE_ENABLE_OIDN
			write_error( error_message, error_message_size, "This RISE build does not include OIDN support" );
			return false;
#endif
		}

		if( settings.path_guiding_enabled ) {
#ifndef RISE_ENABLE_OPENPGL
			write_error( error_message, error_message_size, "This RISE build does not include OpenPGL path guiding support" );
			return false;
#endif
		}

		RISE::SMSConfig sms_config;                         build_sms_config( settings, sms_config );
		RISE::PathGuidingConfig guiding_config;             build_path_guiding_config( settings, guiding_config );
		RISE::AdaptiveSamplingConfig adaptive_config;       build_adaptive_config( settings, adaptive_config );
		RISE::StabilityConfig stability_config;             build_stability_config( settings, stability_config );
		RISE::ProgressiveConfig progressive_config;         build_progressive_config( settings, progressive_config );

		const RISE::OidnQuality oidn_quality = oidn_quality_from_int( settings.oidn_quality );
		const RISE::OidnDevice oidn_device = oidn_device_from_int( settings.oidn_device );
		const RISE::OidnPrefilter oidn_prefilter = oidn_prefilter_from_int( settings.oidn_prefilter );

		RISE::PixelFilterConfig pixel_filter_config;
		build_pixel_filter_config( settings, pixel_filter_config );

		RISE::RadianceMapConfig radiance_map_config;
		build_radiance_map_config( scene, radiance_map_config );
		if( settings.film_transparent != 0 ) {
			radiance_map_config.isBackground = false;
		}

		const uint32_t pixel_samples = std::max<uint32_t>( settings.pixel_samples, 1u );
		const uint32_t light_samples = std::max<uint32_t>( settings.light_samples, 1u );
		const uint32_t max_recursion = std::max<uint32_t>( settings.max_recursion, 1u );
		// Subpath depth fallbacks for BDPT / VCM / MLT: when the
		// caller leaves bidir_max_*_depth at 0, default to the
		// shared `max_recursion` knob (already exposed in the UI).
		const uint32_t bidir_eye   = settings.bidir_max_eye_depth   > 0u ? settings.bidir_max_eye_depth   : max_recursion;
		const uint32_t bidir_light = settings.bidir_max_light_depth > 0u ? settings.bidir_max_light_depth : max_recursion;

		// Resolve the rasterizer kind.  ABI v4 callers populate
		// `use_path_tracing` and leave `rasterizer_kind = 0`; that
		// combination means "use PT-pel if use_path_tracing else
		// legacy pixelpel" — preserving the v4 behaviour.  ABI v5
		// callers set `rasterizer_kind` directly and we ignore
		// `use_path_tracing`.
		uint32_t kind = settings.rasterizer_kind;
		if( kind == RISE_BLENDER_RASTERIZER_PIXELPEL ) {
			kind = settings.use_path_tracing
				? RISE_BLENDER_RASTERIZER_PT_PEL
				: RISE_BLENDER_RASTERIZER_PIXELPEL;
		}

		// Spectral integrators all share a default SpectralConfig:
		// 380–780 nm visible range, 10 bins, 1 stochastic spectral
		// sample/pixel.  Future improvement: expose nm range / bin
		// count / HWSS toggle in the addon UI.
		RISE::SpectralConfig spectral_config;

		switch( kind )
		{
		case RISE_BLENDER_RASTERIZER_PIXELPEL:
			// Legacy non-PT path — drives the recursive shader-op
			// stack (`DefaultDirectLighting` etc.).  SMS unavailable
			// here because SMS lives in the PT integrator only.
			if( !job.SetPixelBasedPelRasterizer(
				pixel_samples, light_samples, max_recursion,
				kShaderName, radiance_map_config, 0, 0.0,
				pixel_filter_config, settings.show_lights != 0,
				settings.oidn_denoise != 0,
				oidn_quality, oidn_device, oidn_prefilter,
				guiding_config, adaptive_config, stability_config, progressive_config ) )
			{
				write_error( error_message, error_message_size, "Failed to create the pixel rasterizer" );
				return false;
			}
			{
				RasterizerRecord rr = { "pixelpel_rasterizer", pixel_samples, light_samples, max_recursion, bidir_eye, bidir_light, true, false, false, false, false, 0u, 0u, 0u, 0.0, false, false };
				record_rasterizer( rr, settings, sms_config, guiding_config, adaptive_config, stability_config, progressive_config, pixel_filter_config, radiance_map_config );
			}
			return true;

		case RISE_BLENDER_RASTERIZER_PT_PEL:
			if( !job.SetPathTracingPelRasterizer(
				pixel_samples, kShaderName, radiance_map_config,
				pixel_filter_config, settings.show_lights != 0,
				sms_config, settings.oidn_denoise != 0,
				oidn_quality, oidn_device, oidn_prefilter,
				guiding_config, adaptive_config, stability_config, progressive_config ) )
			{
				write_error( error_message, error_message_size, "Failed to create the PT-pel rasterizer" );
				return false;
			}
			{
				RasterizerRecord rr = { "pathtracing_pel_rasterizer", pixel_samples, light_samples, max_recursion, bidir_eye, bidir_light, false, false, false, false, false, 0u, 0u, 0u, 0.0, false, false };
				record_rasterizer( rr, settings, sms_config, guiding_config, adaptive_config, stability_config, progressive_config, pixel_filter_config, radiance_map_config );
			}
			return true;

		case RISE_BLENDER_RASTERIZER_PT_SPECTRAL:
			if( !job.SetPathTracingSpectralRasterizer(
				pixel_samples, kShaderName, radiance_map_config,
				pixel_filter_config, settings.show_lights != 0,
				spectral_config, sms_config,
				settings.oidn_denoise != 0,
				oidn_quality, oidn_device, oidn_prefilter,
				adaptive_config, stability_config, progressive_config ) )
			{
				write_error( error_message, error_message_size, "Failed to create the PT-spectral rasterizer" );
				return false;
			}
			{
				RasterizerRecord rr = { "pathtracing_spectral_rasterizer", pixel_samples, light_samples, max_recursion, bidir_eye, bidir_light, false, false, false, false, false, 0u, 0u, 0u, 0.0, false, false };
				record_rasterizer( rr, settings, sms_config, guiding_config, adaptive_config, stability_config, progressive_config, pixel_filter_config, radiance_map_config );
			}
			return true;

		case RISE_BLENDER_RASTERIZER_BDPT_PEL:
			if( !job.SetBDPTPelRasterizer(
				pixel_samples, bidir_eye, bidir_light,
				kShaderName, radiance_map_config, pixel_filter_config,
				settings.show_lights != 0,
				settings.oidn_denoise != 0,
				oidn_quality, oidn_device, oidn_prefilter,
				guiding_config, adaptive_config, stability_config, progressive_config ) )
			{
				write_error( error_message, error_message_size, "Failed to create the BDPT-pel rasterizer" );
				return false;
			}
			{
				RasterizerRecord rr = { "bdpt_pel_rasterizer", pixel_samples, light_samples, max_recursion, bidir_eye, bidir_light, false, true, false, false, false, 0u, 0u, 0u, 0.0, false, false };
				record_rasterizer( rr, settings, sms_config, guiding_config, adaptive_config, stability_config, progressive_config, pixel_filter_config, radiance_map_config );
			}
			return true;

		case RISE_BLENDER_RASTERIZER_BDPT_SPECTRAL:
			if( !job.SetBDPTSpectralRasterizer(
				pixel_samples, bidir_eye, bidir_light,
				kShaderName, radiance_map_config, pixel_filter_config,
				settings.show_lights != 0,
				spectral_config,
				settings.oidn_denoise != 0,
				oidn_quality, oidn_device, oidn_prefilter,
				guiding_config, adaptive_config, stability_config, progressive_config ) )
			{
				write_error( error_message, error_message_size, "Failed to create the BDPT-spectral rasterizer" );
				return false;
			}
			{
				RasterizerRecord rr = { "bdpt_spectral_rasterizer", pixel_samples, light_samples, max_recursion, bidir_eye, bidir_light, false, true, false, false, false, 0u, 0u, 0u, 0.0, false, false };
				record_rasterizer( rr, settings, sms_config, guiding_config, adaptive_config, stability_config, progressive_config, pixel_filter_config, radiance_map_config );
			}
			return true;

		case RISE_BLENDER_RASTERIZER_VCM_PEL:
		{
			// enable_vc / enable_vm default to true when both come
			// in as 0 — otherwise users would have to toggle two
			// extra knobs just to get default VCM behaviour.
			const bool enable_vc = settings.vcm_enable_vc != 0 || ( settings.vcm_enable_vc == 0 && settings.vcm_enable_vm == 0 );
			const bool enable_vm = settings.vcm_enable_vm != 0 || ( settings.vcm_enable_vc == 0 && settings.vcm_enable_vm == 0 );
			if( !job.SetVCMPelRasterizer(
				pixel_samples, bidir_eye, bidir_light,
				kShaderName, radiance_map_config, pixel_filter_config,
				settings.show_lights != 0,
				settings.vcm_merge_radius,
				enable_vc, enable_vm,
				settings.oidn_denoise != 0,
				oidn_quality, oidn_device, oidn_prefilter,
				guiding_config, adaptive_config, stability_config, progressive_config ) )
			{
				write_error( error_message, error_message_size, "Failed to create the VCM-pel rasterizer" );
				return false;
			}
			{
				RasterizerRecord rr = { "vcm_pel_rasterizer", pixel_samples, light_samples, max_recursion, bidir_eye, bidir_light, false, true, true, false, false, 0u, 0u, 0u, 0.0, enable_vc, enable_vm };
				record_rasterizer( rr, settings, sms_config, guiding_config, adaptive_config, stability_config, progressive_config, pixel_filter_config, radiance_map_config );
			}
			return true;
		}

		case RISE_BLENDER_RASTERIZER_VCM_SPECTRAL:
		{
			const bool enable_vc = settings.vcm_enable_vc != 0 || ( settings.vcm_enable_vc == 0 && settings.vcm_enable_vm == 0 );
			const bool enable_vm = settings.vcm_enable_vm != 0 || ( settings.vcm_enable_vc == 0 && settings.vcm_enable_vm == 0 );
			if( !job.SetVCMSpectralRasterizer(
				pixel_samples, bidir_eye, bidir_light,
				kShaderName, radiance_map_config, pixel_filter_config,
				settings.show_lights != 0,
				spectral_config,
				settings.vcm_merge_radius,
				enable_vc, enable_vm,
				settings.oidn_denoise != 0,
				oidn_quality, oidn_device, oidn_prefilter,
				guiding_config, adaptive_config, stability_config, progressive_config ) )
			{
				write_error( error_message, error_message_size, "Failed to create the VCM-spectral rasterizer" );
				return false;
			}
			{
				RasterizerRecord rr = { "vcm_spectral_rasterizer", pixel_samples, light_samples, max_recursion, bidir_eye, bidir_light, false, true, true, false, false, 0u, 0u, 0u, 0.0, enable_vc, enable_vm };
				record_rasterizer( rr, settings, sms_config, guiding_config, adaptive_config, stability_config, progressive_config, pixel_filter_config, radiance_map_config );
			}
			return true;
		}

		case RISE_BLENDER_RASTERIZER_MLT_PEL:
		{
			// PSSMLT defaults — tuned for the same quality envelope
			// as production MLT scenes in scenes/FeatureBased.
			const uint32_t n_bootstrap = settings.mlt_bootstrap > 0 ? settings.mlt_bootstrap : 10000u;
			const uint32_t n_chains    = settings.mlt_chains    > 0 ? settings.mlt_chains    : 8u;
			const uint32_t mutations   = settings.mlt_mutations_per_pixel > 0 ? settings.mlt_mutations_per_pixel : pixel_samples;
			const double   large_step  = settings.mlt_large_step_prob > 0.0f ? double( settings.mlt_large_step_prob ) : 0.3;
			if( !job.SetMLTRasterizer(
				bidir_eye, bidir_light,
				n_bootstrap, n_chains, mutations, large_step,
				kShaderName, settings.show_lights != 0,
				settings.oidn_denoise != 0,
				oidn_quality, oidn_device, oidn_prefilter,
				pixel_filter_config, stability_config ) )
			{
				write_error( error_message, error_message_size, "Failed to create the MLT-pel rasterizer" );
				return false;
			}
			{
				RasterizerRecord rr = { "mlt_rasterizer", pixel_samples, light_samples, max_recursion, bidir_eye, bidir_light, false, false, false, true, false, n_bootstrap, n_chains, mutations, large_step, false, false };
				record_rasterizer( rr, settings, sms_config, guiding_config, adaptive_config, stability_config, progressive_config, pixel_filter_config, radiance_map_config );
			}
			return true;
		}

		case RISE_BLENDER_RASTERIZER_MLT_SPECTRAL:
		{
			const uint32_t n_bootstrap = settings.mlt_bootstrap > 0 ? settings.mlt_bootstrap : 10000u;
			const uint32_t n_chains    = settings.mlt_chains    > 0 ? settings.mlt_chains    : 8u;
			const uint32_t mutations   = settings.mlt_mutations_per_pixel > 0 ? settings.mlt_mutations_per_pixel : pixel_samples;
			const double   large_step  = settings.mlt_large_step_prob > 0.0f ? double( settings.mlt_large_step_prob ) : 0.3;
			if( !job.SetMLTSpectralRasterizer(
				bidir_eye, bidir_light,
				n_bootstrap, n_chains, mutations, large_step,
				kShaderName, settings.show_lights != 0,
				spectral_config,
				settings.oidn_denoise != 0,
				oidn_quality, oidn_device, oidn_prefilter,
				pixel_filter_config, stability_config ) )
			{
				write_error( error_message, error_message_size, "Failed to create the MLT-spectral rasterizer" );
				return false;
			}
			{
				RasterizerRecord rr = { "mlt_spectral_rasterizer", pixel_samples, light_samples, max_recursion, bidir_eye, bidir_light, false, false, false, true, false, n_bootstrap, n_chains, mutations, large_step, false, false };
				record_rasterizer( rr, settings, sms_config, guiding_config, adaptive_config, stability_config, progressive_config, pixel_filter_config, radiance_map_config );
			}
			return true;
		}

		case RISE_BLENDER_RASTERIZER_AUTO_PEL:
			if( !job.SetAutoRasterizer(
				RISE::AutoIntegratorChoice::Auto,
				pixel_samples, kShaderName, radiance_map_config,
				pixel_filter_config, settings.show_lights != 0,
				settings.oidn_denoise != 0,
				oidn_quality, oidn_device, oidn_prefilter,
				guiding_config, adaptive_config, stability_config, progressive_config,
				/*probeEnabled*/ true ) )
			{
				write_error( error_message, error_message_size, "Failed to create the auto rasterizer" );
				return false;
			}
			{
				RasterizerRecord rr = { "auto_rasterizer", pixel_samples, light_samples, max_recursion, bidir_eye, bidir_light, false, false, false, false, true, 0u, 0u, 0u, 0.0, false, false };
				record_rasterizer( rr, settings, sms_config, guiding_config, adaptive_config, stability_config, progressive_config, pixel_filter_config, radiance_map_config );
			}
			return true;

		case RISE_BLENDER_RASTERIZER_AUTO_SPECTRAL:
			if( !job.SetAutoSpectralRasterizer(
				RISE::AutoIntegratorChoice::Auto,
				pixel_samples, kShaderName, radiance_map_config,
				pixel_filter_config, settings.show_lights != 0,
				spectral_config,
				settings.oidn_denoise != 0,
				oidn_quality, oidn_device, oidn_prefilter,
				adaptive_config, stability_config, progressive_config,
				/*probeEnabled*/ true ) )
			{
				write_error( error_message, error_message_size, "Failed to create the auto-spectral rasterizer" );
				return false;
			}
			{
				RasterizerRecord rr = { "auto_spectral_rasterizer", pixel_samples, light_samples, max_recursion, bidir_eye, bidir_light, false, false, false, false, true, 0u, 0u, 0u, 0.0, false, false };
				record_rasterizer( rr, settings, sms_config, guiding_config, adaptive_config, stability_config, progressive_config, pixel_filter_config, radiance_map_config );
			}
			return true;

		default:
			write_error( error_message, error_message_size, "Unknown rasterizer kind" );
			return false;
		}
	}
}

extern "C" int rise_blender_api_version( void )
{
	return RISE_BLENDER_API_VERSION;
}

extern "C" int rise_blender_get_capabilities( rise_blender_capabilities* capabilities )
{
	if( !capabilities ) {
		return 0;
	}

	capabilities->api_version = RISE_BLENDER_API_VERSION;
#ifdef RISE_ENABLE_OIDN
	capabilities->supports_oidn = 1;
#else
	capabilities->supports_oidn = 0;
#endif
#ifdef RISE_ENABLE_OPENPGL
	capabilities->supports_path_guiding = 1;
#else
	capabilities->supports_path_guiding = 0;
#endif
#ifdef RISE_BLENDER_ENABLE_OPENVDB
	capabilities->supports_vdb_volumes = 1;
#else
	capabilities->supports_vdb_volumes = 0;
#endif
	return 1;
}

extern "C" int rise_blender_render_scene(
	const rise_blender_scene* scene,
	const rise_blender_render_settings* settings,
	rise_blender_progress_callback progress_callback,
	rise_blender_image_callback image_callback,
	void* user_data,
	rise_blender_render_result* result,
	char* error_message,
	size_t error_message_size
)
{
	return rise_blender_render_scene_ex(
		scene,
		settings,
		progress_callback,
		0,
		image_callback,
		user_data,
		result,
		error_message,
		error_message_size );
}

namespace {

	// Process-wide engine lock.  RISE's GlobalThreadPool (g_renderParallelDepth),
	// ExpressionMemo, and TriangleMeshGeometryIndexed::AddNamedCornerAttribute /
	// InvalidateSignalBakes require scene building/teardown and parallel rendering
	// to be mutually exclusive process-wide.  Final/preview renders
	// (`rise_blender_render_scene_ex`, called on a background thread) acquire this
	// mutex for their full job lifetime; interactive viewport calls (called on
	// Blender's main UI thread) use `try_to_lock` so they never block the UI while
	// an F12 render is in flight.
	std::mutex g_bridge_engine_mutex;
	std::mutex g_deferred_viewport_destroy_mutex;
	std::vector<rise_blender_viewport_session*> g_deferred_viewport_destroys;

	// Defined after `struct rise_blender_viewport_session` below.
	void drain_deferred_viewport_destroys_locked();
	void release_engine_lock_draining( std::unique_lock<std::mutex>& engine_lock ) noexcept;

	//! Owns the release of `g_bridge_engine_mutex` for one bridge call.
	//!
	//! A viewport destroy that finds the engine busy queues its session for
	//! the current holder to delete.  The holder's last act is to check that
	//! queue and unlock the engine as ONE step under
	//! `g_deferred_viewport_destroy_mutex` (release_engine_lock_draining), and
	//! the destroyer queues under that same mutex, so a queued session is
	//! always seen by some holder -- it is not stranded between the holder's
	//! final drain and its unlock (barring a spurious try_lock failure, which
	//! the standard permits and pthread / SRWLOCK do not exhibit; then it is
	//! deleted by the next bridge call or shutdown).
	//! Declare it right after the lock: objects declared later (the job, the
	//! session mutex guard) are destroyed first, still under the engine lock.
	struct EngineLockScope {
		std::unique_lock<std::mutex>& lock;
		explicit EngineLockScope( std::unique_lock<std::mutex>& l ) : lock( l ) {}
		EngineLockScope( const EngineLockScope& ) = delete;
		EngineLockScope& operator=( const EngineLockScope& ) = delete;
		~EngineLockScope() noexcept { release_engine_lock_draining( lock ); }
	};

} // namespace

namespace {

	//! The scene build a final render runs, from the camera through the
	//! rasterizer.  ABI v28: shared by rise_blender_render_scene_ex and
	//! rise_blender_export_scene, so an export is the render's own
	//! translation rather than a second one.  `progress` may be null (no
	//! cancellation polling).  On failure `error_message` is set and the
	//! caller releases the job.
	bool build_render_job(
		RISE::IJobPriv& job,
		const rise_blender_scene& scene,
		const rise_blender_render_settings& settings,
		ProgressBridge* progress,
		VolumeCacheGuard& volume_cache_guard,
		std::vector<std::string>& warnings,
		char* error_message,
		const size_t error_message_size
	)
	{
		// Top-level BVH for the scene's objects.  CLAUDE.md documents the
		// production default as (leaf=4, depth=32) — same as
		// `InitializeContainers` installs; we re-call to be explicit and to
		// keep this on the documented path.  The previous (leaf=100,
		// depth=8) silently overflowed for any scene with > 25k objects:
		// 2^8 leaves × 100 objects/leaf = 25,600 max-addressable objects.
		// Real Blender scenes (Geometry-Nodes scatters, packed grass,
		// foliage instancing) routinely exceed 80k objects; the overflow
		// collapsed traversal so that primary rays never found a hit, and
		// the whole frame rendered as just the world IBL.  See the
		// lone-monk scene (≈ 87,800 objects) which failed silently under
		// the old caps.
		job.SetPrimaryAcceleration( true, false, 4, 32 );

		if( !configure_camera( job, *scene.camera, error_message, error_message_size ) ) {
			return false;
		}

		std::unordered_set<std::string> expression_painters;
		for( uint32_t i = 0; i < scene.num_painters; ++i ) {
			if( progress && progress->PollStageCancel() ) {
				write_error( error_message, error_message_size, "RISE render canceled" );
				return false;
			}
			if( !add_painter( job, scene.painters[i], error_message, error_message_size ) ) {
				return false;
			}
			if( scene.painters[i].kind == RISE_BLENDER_PAINTER_EXPRESSION &&
				scene.painters[i].name && scene.painters[i].name[0] )
			{
				expression_painters.insert( scene.painters[i].name );
			}
		}

		for( uint32_t i = 0; i < scene.num_modifiers; ++i ) {
			if( !add_modifier( job, scene.modifiers[i], error_message, error_message_size ) ) {
				return false;
			}
		}

		// DL-193 (docs/DEBT_LEDGER.md): tracked here, from the SCENE struct
		// directly rather than from anything `add_material` decides, since
		// `alpha_mode` is authoritative regardless of which model branch a
		// material takes.  Consumed after `configure_rasterizer` below.
		for( uint32_t i = 0; i < scene.num_materials; ++i ) {
			if( !add_material( job, scene.materials[i], error_message, error_message_size, &expression_painters ) ) {
				return false;
			}

		}

		for( uint32_t i = 0; i < scene.num_meshes; ++i ) {
			if( progress && progress->PollStageCancel() ) {
				write_error( error_message, error_message_size, "RISE render canceled" );
				return false;
			}
			if( !add_mesh( job, scene.meshes[i], error_message, error_message_size ) ) {
				return false;
			}
		}

		for( uint32_t i = 0; i < scene.num_objects; ++i ) {
			if( ( i & 63u ) == 0u && progress && progress->PollStageCancel() ) {
				write_error( error_message, error_message_size, "RISE render canceled" );
				return false;
			}
			if( !add_object( job, scene.objects[i], error_message, error_message_size ) ) {
				return false;
			}
		}

		// Hair / fur grooms (ABI v9).  Materials first -- a hair object
		// names one.  Both loops are non-fatal: a failure skips that groom
		// and records a warning for the result struct (see the hair block
		// in the anonymous namespace above for why).
		for( uint32_t i = 0; i < scene.num_hair_materials; ++i ) {
			(void)add_hair_material( job, scene.hair_materials[i], warnings );
		}

		for( uint32_t i = 0; i < scene.num_hair_objects; ++i ) {
			if( progress && progress->PollStageCancel() ) {
				write_error( error_message, error_message_size, "RISE render canceled" );
				return false;
			}
			(void)add_hair_object( job, scene.hair_objects[i], warnings );
		}

		if( !create_and_assign_media( job, scene, settings, volume_cache_guard, error_message, error_message_size ) ) {
			return false;
		}

		for( uint32_t i = 0; i < scene.num_lights; ++i ) {
			if( !add_light( job, scene.lights[i], error_message, error_message_size ) ) {
				return false;
			}
		}

		if( scene.use_world_ambient && scene.world_strength > 1e-6f && color_non_zero( scene.world_color ) ) {
			rise_blender_light ambient;
			std::memset( &ambient, 0, sizeof( ambient ) );
			ambient.name = "rise_blender_world_ambient";
			ambient.type = RISE_BLENDER_LIGHT_AMBIENT;
			ambient.color[0] = scene.world_color[0];
			ambient.color[1] = scene.world_color[1];
			ambient.color[2] = scene.world_color[2];
			ambient.intensity = scene.world_strength;
			if( !add_light( job, ambient, error_message, error_message_size ) ) {
				return false;
			}
		}

		if( !configure_shader( job, settings, error_message, error_message_size ) ) {
			return false;
		}

		if( !configure_rasterizer( job, settings, scene, error_message, error_message_size ) ) {
			return false;
		}

		RISE::IRasterizer* active_rasterizer = job.GetRasterizer();
		if( settings.film_transparent != 0 && active_rasterizer ) {
			active_rasterizer->SetTransparentBackground( true );
		}
		return true;
	}

} // namespace

extern "C" int rise_blender_render_scene_ex(
	const rise_blender_scene* scene,
	const rise_blender_render_settings* settings,
	rise_blender_progress_callback progress_callback,
	rise_blender_progress_info_callback progress_info_callback,
	rise_blender_image_callback image_callback,
	void* user_data,
	rise_blender_render_result* result,
	char* error_message,
	size_t error_message_size
)
{
	write_error( error_message, error_message_size, "" );

	if( result ) {
		result->rgba = 0;
		result->aov_depth = 0;
		result->aov_normal = 0;
		result->aov_albedo = 0;
		result->width = 0;
		result->height = 0;
		result->warnings[0] = 0;
	}

	if( !scene || !scene->camera || !settings || !result ) {
		write_error( error_message, error_message_size, "rise_blender_render_scene received null input" );
		return 0;
	}

	std::unique_lock<std::mutex> engine_lock( g_bridge_engine_mutex );
	EngineLockScope engine_scope( engine_lock );

	RISE::IJobPriv* job = 0;
	try {
		if( !RISE::RISE_CreateJobPriv( &job ) || !job ) {
			write_error( error_message, error_message_size, "Failed to create a RISE job" );
			return 0;
		}

		ProgressBridge progress( progress_callback, progress_info_callback, user_data );
		MemoryRasterizerOutput raster_output( image_callback, user_data );
		VolumeCacheGuard volume_cache_guard;
		struct JobCleanup
		{
			RISE::IJobPriv*& job;
			~JobCleanup()
			{
				if( job ) {
					job->SetProgress( 0 );
					RISE::safe_release( job );
				}
			}
		} cleanup{ job };
		// Non-fatal diagnostics (ABI v9); DL-193 (docs/DEBT_LEDGER.md) adds
		// the alpha/integrator-compatibility warning below, alongside the
		// pre-existing hair-import warnings this vector already carried.
		std::vector<std::string> warnings;

		job->SetProgress( &progress );
		progress.SetTitle( "Building scene" );
		if( progress.Aborted() ) {
			write_error( error_message, error_message_size, "RISE render canceled" );
			return 0;
		}
		if( !build_render_job( *job, *scene, *settings, &progress, volume_cache_guard, warnings,
				error_message, error_message_size ) )
		{
			return 0;
		}
		RISE::IRasterizer* active_rasterizer = job->GetRasterizer();

		if( !job->AddCallbackRasterizerOutput( &raster_output ) ) {
			write_error( error_message, error_message_size, "Failed to attach the rasterizer callback output" );
			RISE::safe_release( job );
			return 0;
		}

		bool raster_ok = false;
		RISE::Rect region_rect( 0, 0, 0, 0 );
		const RISE::Rect* active_region = 0;
		if( settings->use_region != 0 &&
			active_rasterizer &&
			active_rasterizer->HonorsRegion() &&
			settings->region_left <= settings->region_right &&
			settings->region_top <= settings->region_bottom &&
			settings->region_right < settings->width &&
			settings->region_bottom < settings->height )
		{
			region_rect = RISE::Rect(
				settings->region_top,
				settings->region_left,
				settings->region_bottom,
				settings->region_right );
			active_region = &region_rect;
			raster_ok = job->RasterizeRegion(
				settings->region_left,
				settings->region_top,
				settings->region_right,
				settings->region_bottom );
		} else {
			raster_ok = job->Rasterize();
		}

		if( !raster_ok || progress.Aborted() ) {
			if( progress.Aborted() ) {
				write_error( error_message, error_message_size, "RISE render canceled" );
			} else {
				write_error( error_message, error_message_size, "RISE rasterization failed" );
			}
			job->SetProgress( 0 );
			RISE::safe_release( job );
			return 0;
		}

		if( !raster_output.CopyToResult( *result ) ) {
			write_error( error_message, error_message_size, "RISE did not produce an image buffer" );
			RISE::safe_release( job );
			return 0;
		}

		// ABI v26 — Collect requested first-hit AOV render passes (Depth, Normal,
		// Albedo) via RISE's shared AOVBuffers / CollectFirstHitAOVs pipeline.
		if( settings->aov_mask != 0 && result->width > 0 && result->height > 0 ) {
			const bool want_depth  = ( settings->aov_mask & RISE_BLENDER_AOV_DEPTH ) != 0;
			const bool want_normal = ( settings->aov_mask & RISE_BLENDER_AOV_NORMAL ) != 0;
			const bool want_albedo = ( settings->aov_mask & RISE_BLENDER_AOV_ALBEDO ) != 0;
			if( want_depth || want_normal || want_albedo ) {
				const RISE::IScene* pScene = job->GetScene();
				RISE::IShaderManager* pShaderMgr = job->GetShaders();
				RISE::IShader* pDefaultShader = pShaderMgr ? pShaderMgr->GetItem( kShaderName ) : 0;
				struct CasterGuard {
					RISE::IRayCaster* ptr;
					explicit CasterGuard() : ptr( 0 ) {}
					~CasterGuard() { RISE::safe_release( ptr ); }
				} caster_guard;
				if( pScene && pDefaultShader &&
					RISE::RISE_API_CreateRayCaster( &caster_guard.ptr, false, 4, *pDefaultShader, settings->show_lights != 0 ) &&
					caster_guard.ptr )
				{
					caster_guard.ptr->AttachScene( pScene );
					const RISE::Implementation::AOVBuffers::Plan plan( want_albedo, want_normal, want_depth );
					// Use result->width/height (already validated by checked_rgba_storage<float>
					// so pixel_count * 4 * sizeof(float) fits in size_t without overflow).
					RISE::Implementation::AOVBuffers aov_buffers( result->width, result->height, plan );
					// OidnPrefilter::Fast uses the direct first-hit IntersectRaySampled +
					// EvaluateMaterialAOVGuides path, which works identically across all
					// integrators (PT/BDPT/VCM/MLT/Auto/PixelPel) and honors near_clip + modifiers.
					RISE::Implementation::CollectFirstHitAOVs(
						*pScene, *caster_guard.ptr, aov_buffers, 4u, RISE::OidnPrefilter::Fast, active_region );

					const size_t pixel_count = size_t( result->width ) * size_t( result->height );
					if( want_depth && aov_buffers.GetDepthPtr() ) {
						const size_t bytes = pixel_count * sizeof( float );
						result->aov_depth = static_cast<float*>( std::malloc( bytes ) );
						if( result->aov_depth ) {
							const float* src = aov_buffers.GetDepthPtr();
							for( size_t i = 0; i < pixel_count; ++i ) {
								// Blender's Depth pass uses 1e10 for background misses.
								result->aov_depth[i] = ( src[i] > 0.0f && std::isfinite( src[i] ) ) ? src[i] : 1.0e10f;
							}
						} else {
							warnings.push_back( "RISE: failed to allocate Depth AOV buffer." );
						}
					}
					if( want_normal && aov_buffers.GetNormalPtr() ) {
						const size_t bytes = pixel_count * 3u * sizeof( float );
						result->aov_normal = static_cast<float*>( std::malloc( bytes ) );
						if( result->aov_normal ) {
							std::memcpy( result->aov_normal, aov_buffers.GetNormalPtr(), bytes );
						} else {
							warnings.push_back( "RISE: failed to allocate Normal AOV buffer." );
						}
					}
					if( want_albedo && aov_buffers.GetAlbedoPtr() ) {
						const size_t bytes = pixel_count * 3u * sizeof( float );
						result->aov_albedo = static_cast<float*>( std::malloc( bytes ) );
						if( result->aov_albedo ) {
							std::memcpy( result->aov_albedo, aov_buffers.GetAlbedoPtr(), bytes );
						} else {
							warnings.push_back( "RISE: failed to allocate Albedo AOV buffer." );
						}
					}
				} else {
					warnings.push_back( "RISE: failed to create ray caster for AOV pass collection." );
				}
			}
		}

		// Auto-dispatcher resolution (ABI v8): if the active rasterizer is the
		// auto_rasterizer, report the concrete integrator it resolved to + the reason
		// for the Blender UI's "Auto -> X" surfacing.  Queried while the rasterizer is
		// still alive (before the job is released).
		// Non-fatal diagnostics (ABI v9).  Populated only on the success
		// path: a failed render reports through `error_message` instead.
		// DL-193's own alpha/integrator warning is appended to `warnings`
		// BELOW (for the Auto case) before `pack_warnings` runs, so the
		// pack call itself stays at the end of this block, moved past the
		// auto-dispatcher resolution it now depends on.
		result->is_auto = 0;
		result->resolved_integrator[0] = '\0';
		result->resolve_reason[0] = '\0';
		{
			RISE::IRasterizer* active = job->GetRasterizer();
			if( active && active->IsAutoDispatcher() ) {
				result->is_auto = 1;
				std::snprintf( result->resolved_integrator, sizeof( result->resolved_integrator ),
					"%s", active->ResolvedIntegratorName() );
				std::snprintf( result->resolve_reason, sizeof( result->resolve_reason ),
					"%s", active->ResolveReason() );


			}
		}

		pack_warnings( warnings, result->warnings, sizeof( result->warnings ) );

		if( job ) {
			job->SetProgress( 0 );
		}
		RISE::safe_release( job );
		return 1;
	} catch( const std::exception& failure ) {
		RISE::safe_release( job );
		rise_blender_free_render_result( result );
		result->warnings[0] = 0;
		write_error( error_message, error_message_size, failure.what() );
		return 0;
	} catch( ... ) {
		RISE::safe_release( job );
		rise_blender_free_render_result( result );
		result->warnings[0] = 0;
		write_error( error_message, error_message_size, "Unexpected error during Blender render" );
		return 0;
	}
}

extern "C" void rise_blender_free_render_result( rise_blender_render_result* result )
{
	if( !result ) {
		return;
	}

	if( result->rgba ) {
		std::free( result->rgba );
	}
	if( result->aov_depth ) {
		std::free( result->aov_depth );
	}
	if( result->aov_normal ) {
		std::free( result->aov_normal );
	}
	if( result->aov_albedo ) {
		std::free( result->aov_albedo );
	}

	result->rgba = 0;
	result->aov_depth = 0;
	result->aov_normal = 0;
	result->aov_albedo = 0;
	result->width = 0;
	result->height = 0;
}

namespace {

	class ViewportRasterizerOutput :
		public virtual RISE::IRasterizerOutput,
		public virtual RISE::Implementation::Reference
	{
		std::vector<float> rgba_;
		uint32_t width_ = 0;
		uint32_t height_ = 0;
	protected:
		~ViewportRasterizerOutput() override {}
	public:
		void OutputIntermediateImage( const RISE::IRasterImage&, const RISE::Rect* ) override {}

		void OutputImage( const RISE::IRasterImage& pImage, const RISE::Rect*, const unsigned int ) override
		{
			const unsigned int w = pImage.GetWidth();
			const unsigned int h = pImage.GetHeight();
			if( w == 0 || h == 0 ) {
				return;
			}
			const RGBAStorageLayout layout = checked_rgba_storage<float>( w, h );
			rgba_.resize( layout.values );
			width_ = w;
			height_ = h;
			for( unsigned int y = 0; y < h; ++y ) {
				for( unsigned int x = 0; x < w; ++x ) {
					const RISE::RISEColor c = pImage.GetPEL( x, y );
					const size_t idx = rgba_value_offset( y, x, w );
					rgba_[idx + 0] = static_cast<float>( c.base[0] );
					rgba_[idx + 1] = static_cast<float>( c.base[1] );
					rgba_[idx + 2] = static_cast<float>( c.base[2] );
					rgba_[idx + 3] = static_cast<float>( c.a );
				}
			}
		}

		bool CopyToResult( rise_blender_render_result& result ) const
		{
			if( width_ == 0 || height_ == 0 || rgba_.empty() ) {
				return false;
			}
			const RGBAStorageLayout layout = checked_rgba_storage<float>( width_, height_ );
			float* buffer = static_cast<float*>( std::malloc( layout.bytes ) );
			if( !buffer ) {
				return false;
			}
			std::memcpy( buffer, rgba_.data(), layout.bytes );
			result.rgba = buffer;
			result.width = width_;
			result.height = height_;
			return true;
		}
	};

} // namespace

struct rise_blender_viewport_session
{
	RISE::IJobPriv* job = 0;
	RISE::IRasterizer* rasterizer = 0;
	RISE::IRayCaster* preview_caster = 0;
	RISE::IRayCaster* polish_caster = 0;
	VolumeCacheGuard volume_cache_guard;
	std::vector<std::string> warnings;
	std::mutex mutex;

	~rise_blender_viewport_session()
	{
		if( rasterizer ) {
			rasterizer->FreeRasterizerOutputs();
		}
		RISE::safe_release( rasterizer );
		RISE::safe_release( preview_caster );
		RISE::safe_release( polish_caster );
		RISE::safe_release( job );
	}
};

namespace {

	void drain_deferred_viewport_destroys_locked()
	{
		std::vector<rise_blender_viewport_session*> pending;
		{
			std::lock_guard<std::mutex> lock( g_deferred_viewport_destroy_mutex );
			pending.swap( g_deferred_viewport_destroys );
		}
		for( rise_blender_viewport_session* s : pending ) {
			delete s;
		}
	}

	void release_engine_lock_draining( std::unique_lock<std::mutex>& engine_lock ) noexcept
	{
		if( !engine_lock.owns_lock() ) {
			return;
		}
		for( ;; ) {
			std::vector<rise_blender_viewport_session*> pending;
			{
				std::lock_guard<std::mutex> defer_lock( g_deferred_viewport_destroy_mutex );
				if( g_deferred_viewport_destroys.empty() ) {
					// Unlock while still holding the deferral mutex: a destroy
					// that queues after this point finds the engine free.
					engine_lock.unlock();
					return;
				}
				pending.swap( g_deferred_viewport_destroys );
			}
			for( rise_blender_viewport_session* s : pending ) {
				try {
					delete s;
				} catch( ... ) {
				}
			}
		}
	}

} // namespace

extern "C" rise_blender_viewport_session* rise_blender_viewport_create(
	const rise_blender_scene* scene,
	const rise_blender_render_settings* settings,
	char* error_message,
	size_t error_message_size
)
{
	write_error( error_message, error_message_size, "" );
	if( !scene || !scene->camera || !settings ) {
		write_error( error_message, error_message_size, "rise_blender_viewport_create received null input" );
		return 0;
	}

	std::unique_lock<std::mutex> engine_lock( g_bridge_engine_mutex, std::try_to_lock );
	if( !engine_lock.owns_lock() ) {
		write_error( error_message, error_message_size, "RISE engine busy (another call -- a render, export, preview or viewport build -- holds the engine)" );
		return 0;
	}
	EngineLockScope engine_scope( engine_lock );

	std::unique_ptr<rise_blender_viewport_session> session;
	try {
		session.reset( new rise_blender_viewport_session() );
		if( !RISE::RISE_CreateJobPriv( &session->job ) || !session->job ) {
			write_error( error_message, error_message_size, "Failed to create a RISE job for viewport" );
			return 0;
		}
		RISE::IJobPriv& job = *session->job;

		if( !configure_camera( job, *scene->camera, error_message, error_message_size ) ) {
			return 0;
		}

		std::unordered_set<std::string> expression_painters;
		for( uint32_t i = 0; i < scene->num_painters; ++i ) {
			if( !add_painter( job, scene->painters[i], error_message, error_message_size ) ) {
				return 0;
			}
			if( scene->painters[i].kind == RISE_BLENDER_PAINTER_EXPRESSION && scene->painters[i].name ) {
				expression_painters.insert( scene->painters[i].name );
			}
		}
		for( uint32_t i = 0; i < scene->num_modifiers; ++i ) {
			if( !add_modifier( job, scene->modifiers[i], error_message, error_message_size ) ) {
				return 0;
			}
		}
		for( uint32_t i = 0; i < scene->num_materials; ++i ) {
			if( !add_material( job, scene->materials[i], error_message, error_message_size, &expression_painters ) ) {
				return 0;
			}
		}
		for( uint32_t i = 0; i < scene->num_meshes; ++i ) {
			if( !add_mesh( job, scene->meshes[i], error_message, error_message_size ) ) {
				return 0;
			}
		}
		for( uint32_t i = 0; i < scene->num_objects; ++i ) {
			if( !add_object( job, scene->objects[i], error_message, error_message_size ) ) {
				return 0;
			}
		}
		for( uint32_t i = 0; i < scene->num_hair_materials; ++i ) {
			(void)add_hair_material( job, scene->hair_materials[i], session->warnings );
		}
		for( uint32_t i = 0; i < scene->num_hair_objects; ++i ) {
			(void)add_hair_object( job, scene->hair_objects[i], session->warnings );
		}
		if( !create_and_assign_media( job, *scene, *settings, session->volume_cache_guard, error_message, error_message_size ) ) {
			return 0;
		}
		for( uint32_t i = 0; i < scene->num_lights; ++i ) {
			if( !add_light( job, scene->lights[i], error_message, error_message_size ) ) {
				return 0;
			}
		}
		if( scene->use_world_ambient && scene->world_strength > 1e-6f && color_non_zero( scene->world_color ) ) {
			rise_blender_light ambient;
			std::memset( &ambient, 0, sizeof( ambient ) );
			ambient.name = "rise_blender_world_ambient";
			ambient.type = RISE_BLENDER_LIGHT_AMBIENT;
			ambient.color[0] = scene->world_color[0];
			ambient.color[1] = scene->world_color[1];
			ambient.color[2] = scene->world_color[2];
			ambient.intensity = scene->world_strength;
			if( !add_light( job, ambient, error_message, error_message_size ) ) {
				return 0;
			}
		}

		// Attach world radiance map if authored so environment lighting shows in viewport.
		RISE::IScenePriv* pScenePriv = job.GetScene();
		if( pScenePriv && scene->world_radiance_painter_name && scene->world_radiance_painter_name[0] ) {
			RISE::IPainterManager* pmgr = job.GetPainters();
			RISE::IPainter* pEnv = pmgr ? pmgr->GetItem( scene->world_radiance_painter_name ) : 0;
			if( pEnv ) {
				RISE::IRadianceMap* pRm = 0;
				if( RISE::RISE_API_CreateRadianceMap( &pRm, *pEnv, double( scene->world_radiance_scale ) ) && pRm ) {
					pRm->SetOrientation( RISE::Vector3(
						double( scene->world_radiance_orientation[0] ),
						double( scene->world_radiance_orientation[1] ),
						double( scene->world_radiance_orientation[2] ) ) );
					pScenePriv->SetGlobalRadianceMap( pRm );
					pRm->release();
				}
			}
		}

		if( !RISE::Implementation::CreateInteractiveMaterialPreviewPipeline(
				&session->rasterizer, &session->preview_caster, &session->polish_caster ) ||
			!session->rasterizer )
		{
			write_error( error_message, error_message_size, "Failed to create interactive preview rasterizer" );
			return 0;
		}

		if( pScenePriv && pScenePriv->GetObjects() ) {
			pScenePriv->GetObjects()->PrepareForRendering();
		}

		return session.release();
	} catch( const std::exception& failure ) {
		write_error( error_message, error_message_size, failure.what() );
		return 0;
	} catch( ... ) {
		write_error( error_message, error_message_size, "Unexpected error creating RISE viewport session" );
		return 0;
	}
}

extern "C" int rise_blender_viewport_render(
	rise_blender_viewport_session* session,
	const rise_blender_camera* camera,
	int use_polish,
	rise_blender_render_result* result,
	char* error_message,
	size_t error_message_size
)
{
	write_error( error_message, error_message_size, "" );
	if( result ) {
		result->rgba = 0;
		result->aov_depth = 0;
		result->aov_normal = 0;
		result->aov_albedo = 0;
		result->width = 0;
		result->height = 0;
		result->is_auto = 0;
		result->resolved_integrator[0] = '\0';
		result->resolve_reason[0] = '\0';
		result->warnings[0] = '\0';
	}
	if( !session || !session->job || !session->rasterizer || !camera || !result ) {
		write_error( error_message, error_message_size, "rise_blender_viewport_render received null input" );
		return 0;
	}

	std::unique_lock<std::mutex> engine_lock( g_bridge_engine_mutex, std::try_to_lock );
	if( !engine_lock.owns_lock() ) {
		write_error( error_message, error_message_size, "RISE engine busy (another call -- a render, export, preview or viewport build -- holds the engine)" );
		return 0;
	}
	EngineLockScope engine_scope( engine_lock );

	std::lock_guard<std::mutex> lock( session->mutex );
	try {
		(void)session->job->RemoveCamera( "default" );
		if( !configure_camera( *session->job, *camera, error_message, error_message_size ) ) {
			return 0;
		}

		RISE::IScenePriv* pScene = session->job->GetScene();
		if( !pScene ) {
			write_error( error_message, error_message_size, "Viewport session has no active RISE scene" );
			return 0;
		}

		auto* ipr = dynamic_cast<RISE::Implementation::InteractivePelRasterizer*>( session->rasterizer );
		if( ipr ) {
			if( use_polish != 0 ) {
				ipr->SetIdleMode( true );
				ipr->SetSampleCount( 4u );
				ipr->SetPreviewDenoiseMode( RISE::Implementation::InteractivePelRasterizer::PreviewDenoise_Fast );
			} else {
				ipr->SetIdleMode( false );
				ipr->SetSampleCount( 1u );
				ipr->SetPreviewDenoiseMode( RISE::Implementation::InteractivePelRasterizer::PreviewDenoise_Off );
			}
		}

		struct OutputGuard {
			RISE::IRasterizer* rast;
			ViewportRasterizerOutput* out;
			OutputGuard( RISE::IRasterizer* r, ViewportRasterizerOutput* o ) : rast( r ), out( o ) {}
			~OutputGuard() {
				if( rast ) rast->FreeRasterizerOutputs();
				RISE::safe_release( out );
			}
		} out_guard( session->rasterizer, new ViewportRasterizerOutput() );
		session->rasterizer->FreeRasterizerOutputs();
		session->rasterizer->AddRasterizerOutput( out_guard.out );
		session->rasterizer->AttachToScene( pScene );
		session->rasterizer->RasterizeScene( *pScene, 0, 0 );

		const bool copied = out_guard.out->CopyToResult( *result );
		if( !copied ) {
			write_error( error_message, error_message_size, "Viewport rasterizer did not produce an image buffer" );
			return 0;
		}

		pack_warnings( session->warnings, result->warnings, sizeof( result->warnings ) );
		return 1;
	} catch( const std::exception& failure ) {
		rise_blender_free_render_result( result );
		write_error( error_message, error_message_size, failure.what() );
		return 0;
	} catch( ... ) {
		rise_blender_free_render_result( result );
		write_error( error_message, error_message_size, "Unexpected error during RISE viewport render" );
		return 0;
	}
}

extern "C" int rise_blender_viewport_set_object_transforms(
	rise_blender_viewport_session* session,
	const char* const* names,
	const float* matrices,
	uint32_t count,
	char* error_message,
	size_t error_message_size
)
{
	write_error( error_message, error_message_size, "" );
	if( !session || !session->job || ( count > 0 && ( !names || !matrices ) ) ) {
		write_error( error_message, error_message_size, "rise_blender_viewport_set_object_transforms received null input" );
		return 0;
	}

	std::unique_lock<std::mutex> engine_lock( g_bridge_engine_mutex, std::try_to_lock );
	if( !engine_lock.owns_lock() ) {
		write_error( error_message, error_message_size, "RISE engine busy (another call -- a render, export, preview or viewport build -- holds the engine)" );
		return 0;
	}
	EngineLockScope engine_scope( engine_lock );

	std::lock_guard<std::mutex> lock( session->mutex );
	try {
		RISE::IObjectManager* objects = session->job->GetObjects();
		if( !objects ) {
			write_error( error_message, error_message_size, "Viewport session has no object manager" );
			return 0;
		}

		// Validate everything first: the edit is all-or-nothing, so a bad
		// name or matrix leaves the session exactly as it was.
		std::vector<RISE::IObjectPriv*> targets( count, 0 );
		for( uint32_t i = 0; i < count; ++i ) {
			if( !names[i] ) {
				write_error( error_message, error_message_size, "Viewport transform update has a null object name" );
				return 0;
			}
			targets[i] = objects->GetItem( names[i] );
			if( !targets[i] ) {
				const std::string message = std::string( "Viewport transform update names an unknown object: " ) + names[i];
				write_error( error_message, error_message_size, message.c_str() );
				return 0;
			}
			for( uint32_t k = 0; k < 16; ++k ) {
				if( !std::isfinite( matrices[size_t( i ) * 16u + k] ) ) {
					const std::string message = std::string( "Viewport transform update has a non-finite matrix for object: " ) + names[i];
					write_error( error_message, error_message_size, message.c_str() );
					return 0;
				}
			}
		}

		// The same chain SceneEditor runs for a live transform edit
		// (SceneEditor.cpp header: finalize, reset runtime data, invalidate
		// the spatial structure), then rebuild the TLAS once for the batch.
		bool movedEmitter = false;
		for( uint32_t i = 0; i < count; ++i ) {
			RISE::IObjectPriv* object = targets[i];
			object->ClearAllTransforms();
			object->PushTopTransStack( blender_matrix_to_rise_matrix( matrices + size_t( i ) * 16u ) );
			object->FinalizeTransformations();
			object->ResetRuntimeData();
			const RISE::IMaterial* material = object->GetMaterial();
			movedEmitter = movedEmitter || ( material && material->GetEmitter() );
		}
		if( count > 0 ) {
			objects->InvalidateSpatialStructure();
			objects->PrepareForRendering();
		}
		// A moved EMISSIVE object changes its luminary's area and position,
		// which the light sampler caches when a caster attaches; bump the
		// light topology generation so the next attach rebuilds it
		// (SceneEditor::BumpSceneLightGenerationIfMaterialEmits).
		if( movedEmitter ) {
			if( RISE::Implementation::Scene* concrete = dynamic_cast<RISE::Implementation::Scene*>( session->job->GetScene() ) ) {
				concrete->BumpLightTopologyGeneration();
			}
		}
		return 1;
	} catch( const std::exception& failure ) {
		write_error( error_message, error_message_size, failure.what() );
		return 0;
	} catch( ... ) {
		write_error( error_message, error_message_size, "Unexpected error updating RISE viewport transforms" );
		return 0;
	}
}

extern "C" void rise_blender_viewport_destroy( rise_blender_viewport_session* session )
{
	if( !session ) {
		return;
	}
	// Lock order: the deferral mutex, THEN a non-blocking try on the engine
	// lock.  A holder takes them the other way round only in
	// release_engine_lock_draining, where it BLOCKS on the deferral mutex
	// while we never block on the engine, so there is no deadlock -- and
	// because the holder unlocks the engine under the deferral mutex, a
	// session queued here is always drained by that holder or a later one.
	// A destroy reached on the thread that itself HOLDS the engine (a Python
	// __del__ run from a render callback) try-locks a mutex it owns: formally
	// undefined in the standard, in practice a failed try on pthread and
	// SRWLOCK, so the session is queued and drained when that call returns.
	try {
		std::unique_lock<std::mutex> defer_lock( g_deferred_viewport_destroy_mutex );
		std::unique_lock<std::mutex> engine_lock( g_bridge_engine_mutex, std::try_to_lock );
		if( !engine_lock.owns_lock() ) {
			g_deferred_viewport_destroys.push_back( session );
			return;
		}
		defer_lock.unlock();
		EngineLockScope engine_scope( engine_lock );
		delete session;
	} catch( ... ) {
		// push_back failed to allocate: leak the session rather than delete
		// it under a render that may still be using RISE's shared state.
	}
}

extern "C" int rise_blender_export_scene(
	const rise_blender_scene* scene,
	const rise_blender_render_settings* settings,
	const char* scene_path,
	char* warnings_out,
	size_t warnings_size,
	char* error_message,
	size_t error_message_size
)
{
	write_error( error_message, error_message_size, "" );
	if( warnings_out && warnings_size ) {
		warnings_out[0] = '\0';
	}
	if( !scene || !scene->camera || !settings || !scene_path || !scene_path[0] ) {
		write_error( error_message, error_message_size, "rise_blender_export_scene received null input" );
		return 0;
	}

	// Blocking, deliberately: an export is a one-off user action that must
	// not fail just because the engine is in use.  It can wait for a whole
	// viewport build, an object move's TLAS rebuild, or a material-preview
	// render (each holds the engine); none of those holders waits on the
	// caller, and ctypes releases the GIL while this waits, so the wait is
	// bounded by that work and cannot deadlock.  (A final render cannot
	// overlap it: the export runs as Blender's one render pass.)
	std::unique_lock<std::mutex> engine_lock( g_bridge_engine_mutex );
	EngineLockScope engine_scope( engine_lock );

	RISE::IJobPriv* job = 0;
	try {
		std::error_code ec;
		// UTF-8 from the add-on on every platform (u8path, not the narrow
		// constructor that Windows reads in the ANSI code page).
		const std::filesystem::path path = std::filesystem::absolute( std::filesystem::u8path( scene_path ), ec ).lexically_normal();
		if( ec || path.filename().empty() ) {
			write_error( error_message, error_message_size, "export: the destination path is not a file path" );
			return 0;
		}
		SceneTextRecorder recorder( path );
		if( !SceneTextRecorder::ValueIsWritable( recorder.assets_dir().u8string() ) ) {
			write_error( error_message, error_message_size,
				"export: the destination folder's path contains '#', '{', '}', '/*', a tab or two spaces in a row, which a .RISEscene file reference cannot hold" );
			return 0;
		}
#ifdef _WIN32
		// The export writes through wide-character paths, but RISE's file
		// readers (DiskFileReadBuffer, the scalar_painter `file` form) open
		// their narrow path through the ANSI code page: a scene in a
		// non-ASCII folder could not load its own assets.  Refuse it.
		{
			// The whole path: the scene file itself is opened the same way.
			const std::string destination = path.u8string();
			for( const char c : destination ) {
				if( static_cast<unsigned char>( c ) >= 0x80 ) {
					write_error( error_message, error_message_size,
						"export: on Windows the destination path must be ASCII (RISE's readers open files through the "
						"ANSI code page, so RISE could not open the exported scene or its assets there)" );
					return 0;
				}
			}
		}
#endif
		if( !recorder.CheckDestination() || !recorder.ok() ) {
			write_error( error_message, error_message_size, recorder.error().c_str() );
			return 0;
		}
		struct RecorderScope {
			explicit RecorderScope( SceneTextRecorder* r ) { t_scene_recorder = r; }
			~RecorderScope() { t_scene_recorder = 0; }
		} recorder_scope( &recorder );

		// Same lifetime order as rise_blender_render_scene_ex: the job is
		// released before the volume cache it may have read from.
		VolumeCacheGuard volume_cache_guard;
		struct JobRelease {
			RISE::IJobPriv*& job;
			~JobRelease() { RISE::safe_release( job ); }
		} release{ job };

		if( !RISE::RISE_CreateJobPriv( &job ) || !job ) {
			write_error( error_message, error_message_size, "Failed to create a RISE job" );
			return 0;
		}

		std::vector<std::string> warnings;
		if( !build_render_job( *job, *scene, *settings, 0, volume_cache_guard, warnings, error_message, error_message_size ) ) {
			return 0;
		}

		// The render's image goes back to Blender through a callback; a
		// standalone scene writes it next to itself instead.
		{
			const std::filesystem::path rendered = path.parent_path() / "rendered";
			ChunkText output( recorder, "file_rasterizeroutput" );
			output.Str( "pattern", ( rendered / recorder.stem() ).u8string() );
			output.Str( "type", "PNG" );
			output.Str( "bpp", "8" );
			output.Str( "color_space", "sRGB" );
			output.Commit();
		}

		for( const std::string& w : warnings ) {
			recorder.Warn( w );
		}
		if( !recorder.ok() ) {
			write_error( error_message, error_message_size, recorder.error().c_str() );
			return 0;
		}

		if( !recorder.Commit( recorder.Text() ) ) {
			write_error( error_message, error_message_size, recorder.error().c_str() );
			return 0;
		}
		// The output folder the scene names, made only once the export
		// stands (a failed export leaves nothing new behind).  A failure here
		// does not undo the export -- the scene is written -- but is reported:
		// its render would have nowhere to write.
		ec.clear();
		std::filesystem::create_directories( path.parent_path() / "rendered", ec );
		if( ec || !std::filesystem::is_directory( path.parent_path() / "rendered", ec ) ) {
			recorder.Warn( "Could not create the '" + ( path.parent_path() / "rendered" ).u8string() +
				"' folder the exported scene renders into; create it before rendering the scene." );
		}

		// Logged in full, and packed with a truncation note when they do
		// not fit the caller's buffer (as a render's warnings are).
		for( const std::string& w : recorder.warnings() ) {
			RISE::GlobalLog()->PrintEx( RISE::eLog_Warning, "RISE export: %s", w.c_str() );
		}
		pack_warnings( recorder.warnings(), warnings_out, warnings_size );
		return 1;
	} catch( const std::exception& failure ) {
		write_error( error_message, error_message_size, failure.what() );
		return 0;
	} catch( ... ) {
		write_error( error_message, error_message_size, "Unexpected error exporting the RISE scene" );
		return 0;
	}
}

extern "C" void rise_blender_shutdown( void )
{
	std::unique_lock<std::mutex> engine_lock( g_bridge_engine_mutex );
	// Released through the draining scope, like every other holder, so a
	// viewport destroy queued while this runs is still deleted.
	EngineLockScope engine_scope( engine_lock );
	drain_deferred_viewport_destroys_locked();
	RISE::GlobalLogCleanupAndShutdown();
}
