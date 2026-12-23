//////////////////////////////////////////////////////////////////////
//
//  KernelLibraryMac.mm - The embedded GPU kernels, programs compiled at
//    run time, and the check of both.  See KernelLibrary.h.
//
//    This file includes no kernel header: an edit of one shall compile
//    the kernels again and nothing else.
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#if !__has_feature(objc_arc)
#error "The Metal objects of the kernel library are released by ARC"
#endif

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include "KernelLibrary.h"

#include <algorithm>
#include <atomic>
#include <limits>
#include <set>
#include <sstream>

// Defined in KernelLibraryData.S.  The table of headers ends with a null name.
extern "C"
{
	extern const unsigned char rise_kernel_library[];
	extern const unsigned char rise_kernel_library_end[];
	extern const RISE::RenderCore::KernelHeader rise_kernel_headers[];
	extern const char rise_kernel_source_sha256[];
}

namespace RISE
{
	namespace RenderCore
	{
		namespace
		{
			std::atomic<bool> g_warningsAreErrors( false );

			std::string Reason( NSError* error )
			{
				const char* text = [[error localizedDescription] UTF8String];
				return text ? text : "Metal gave no reason";
			}

			const char* const kSpace = " \t\r\f\v";

			bool IsDigit( const char c )
			{
				return ( c >= '0' && c <= '9' ) || ( c >= 'a' && c <= 'f' ) || ( c >= 'A' && c <= 'F' );
			}

			//! The preprocessor directive of a line without its '#', without
			//! comments and without spaces at its ends, or an empty string.
			//! \param inComment Whether a /* */ comment is open; kept from line to line
			std::string Directive( const std::string& line, bool& inComment )
			{
				std::string code;
				for( std::size_t i=0; i<line.size(); ) {
					// The ' in 1'000 is not a quote.
					const bool quote = line[i] == '"' ||
						( line[i] == '\'' && !( i > 0 && IsDigit( line[i-1] ) ) );
					if( inComment ) {
						const std::size_t end = line.find( "*/", i );
						inComment = end == std::string::npos;
						i = inComment ? line.size() : end + 2;
					} else if( line.compare( i, 2, "/*" ) == 0 ) {
						inComment = true;
						i += 2;
					} else if( line.compare( i, 2, "//" ) == 0 ) {
						break;
					} else if( quote ) {
						std::size_t end = i + 1;
						while( end < line.size() && line[end] != line[i] ) {
							end += line[end] == '\\' ? 2 : 1;
						}
						end = std::min( end + 1, line.size() );
						code.append( line, i, end - i );
						i = end;
					} else {
						code += line[i++];
					}
				}
				const std::size_t hash = code.find_first_not_of( kSpace );
				if( hash == std::string::npos || code[hash] != '#' ) {
					return std::string();
				}
				const std::size_t begin = code.find_first_not_of( kSpace, hash + 1 );
				return begin == std::string::npos ? std::string() :
					code.substr( begin, code.find_last_not_of( kSpace ) + 1 - begin );
			}

			bool StartsWith( const std::string& text, const char* const word )
			{
				return text.compare( 0, std::char_traits<char>::length( word ), word ) == 0;
			}

			//! What a directive includes: "X.h" or <X>.  Empty if it is no
			//! #include or #import, "?" if it has another form.
			std::string Included( const std::string& directive )
			{
				const std::size_t word = StartsWith( directive, "include" ) ? 7 : StartsWith( directive, "import" ) ? 6 : 0;
				if( word == 0 ) {
					return std::string();
				}
				const std::size_t begin = directive.find_first_not_of( kSpace, word );
				if( begin != std::string::npos && ( directive[begin] == '"' || directive[begin] == '<' ) ) {
					const std::size_t end = directive.find( directive[begin] == '"' ? '"' : '>', begin + 1 );
					if( end == directive.size() - 1 ) {
						return directive.substr( begin );
					}
				}
				return "?";
			}

			//! Appends one source to `expanded`.  `included` has the headers that are already in it.
			//! Line markers make the compiler's messages name the original file and line.
			bool Expand(
				const std::string& source, const std::string& name,
				std::set<std::string>& included, std::string& expanded, std::string& error )
			{
				const EmbeddedKernels& kernels = *GetEmbeddedKernels();
				std::istringstream lines( source );
				std::string line;
				bool inComment = false;
				int conditions = 0;
				for( int number=1; std::getline( lines, line ); ++number ) {
					const bool commentBefore = inComment;
					const std::string directive = Directive( line, inComment );
					const std::string include = Included( directive );
					// What a replaced line keeps: the end of a comment that began before
					// it, and the beginning of one that goes on after it.
					const std::string commentEnd = commentBefore ? "*/" : "";
					const std::string commentBegin = inComment ? " /*" : "";
					if( StartsWith( directive, "if" ) ) {
						++conditions;
					} else if( StartsWith( directive, "endif" ) ) {
						--conditions;
					} else if( StartsWith( directive, "pragma" ) && directive.find( "once" ) != std::string::npos ) {
						// True for every header here, and a warning in a main file.
						line = commentEnd + commentBegin;
					} else if( !include.empty() && include[0] != '<' ) {
						const std::string where = name + ":" + std::to_string( number ) + ": #" + directive + ": ";
						if( include[0] != '"' ) {
							error = where + "only #include \"X.h\" and #include <X> are possible";
							return false;
						}
						std::string file = include.substr( 1, include.size() - 2 );
						if( StartsWith( file, "../kernel/" ) ) {
							file.erase( 0, 10 );
						}
						const KernelHeader* const end = kernels.headers + kernels.headerCount;
						const KernelHeader* const header = std::find_if( kernels.headers, end,
							[&]( const KernelHeader& h ) { return file == h.name; } );
						if( header == end ) {
							error = where + "there is no such kernel header";
							return false;
						}
						if( conditions > 0 ) {
							error = where + "a kernel header cannot be included inside #if";
							return false;
						}
						line = commentEnd + commentBegin;
						if( included.insert( file ).second ) {
							const std::string path = "RenderCore/kernel/" + file;
							expanded += commentEnd + "\n# 1 \"" + path + "\" 1\n";
							if( !Expand( std::string( header->text, header->size ), path, included, expanded, error ) ) {
								return false;
							}
							line = "# " + std::to_string( number + 1 ) + " \"" + name + "\" 2" + commentBegin;
						}
					}
					expanded += line + "\n";
				}
				return true;
			}

			id<MTLLibrary> Compile( id<MTLDevice> device, const std::string& text, std::string& error )
			{
				NSString* const source = [[NSString alloc] initWithBytes:text.data() length:text.size()
					encoding:NSUTF8StringEncoding];
				if( !source ) {
					error = "the program is not UTF-8 text";
					return nil;
				}
				// As in build/scripts/compile_metal.sh.
				MTLCompileOptions* const options = [MTLCompileOptions new];
				options.languageVersion = MTLLanguageVersion4_1;
				options.mathFloatingPointFunctions = MTLMathFloatingPointFunctionsPrecise;
				NSError* failure = nil;
				id<MTLLibrary> const library = [device newLibraryWithSource:source options:options error:&failure];
				if( !library ) {
					error = Reason( failure );
				}
				return library;
			}

			//! The warnings of the compiler about a program that compiles.
			std::string Warnings( id<MTLDevice> device, const std::string& text )
			{
				// Metal returns warnings only together with an error.  So the
				// program gets a call of a function that does not exist: the
				// linker finds that, when the compiler has given all warnings.
				std::string messages;
				if( Compile( device,
					"#pragma clang diagnostic warning \"-Wall\"\n"
					"#pragma clang diagnostic warning \"-Wextra\"\n" + text +
					"\n# 1 \"RISE check for warnings\"\n"
					"void rise_check_for_warnings();\n"
					"kernel void rise_check_for_warnings_kernel() { rise_check_for_warnings(); }\n", messages ) ) {
					return "the check for warnings does not work with this version of Metal";
				}
				// If the error is another one, all of it is returned.
				return messages.substr( 0, messages.find( "Undefined symbol" ) );
			}

			id<MTLLibrary> CompileProgram(
				id<MTLDevice> device, const std::string& source, const std::string& name,
				const bool warningsAreErrors, std::string& error )
			{
				std::string text;
				if( !ExpandKernelIncludes( source, name, text, error ) ) {
					return nil;
				}
				id<MTLLibrary> const library = Compile( device, text, error );
				if( !library || !warningsAreErrors ) {
					return library;
				}
				error = Warnings( device, text );
				return error.empty() ? library : nil;
			}

			//! Runs a kernel for `threads` threads and waits for the result.
			bool Run( id<MTLLibrary> library, NSString* kernel,
				NSArray<id<MTLBuffer> >* buffers, const NSUInteger threads, std::string& error )
			{
				id<MTLDevice> const device = [library device];
				id<MTLFunction> const function = [library newFunctionWithName:kernel];
				if( !function ) {
					error = std::string( "there is no kernel " ) + [kernel UTF8String];
					return false;
				}
				NSError* failure = nil;
				id<MTLComputePipelineState> const pipeline =
					[device newComputePipelineStateWithFunction:function error:&failure];
				if( !pipeline ) {
					error = Reason( failure );
					return false;
				}
				id<MTLCommandQueue> const queue = [device newCommandQueue];
				id<MTLCommandBuffer> const commands = [queue commandBuffer];
				id<MTLComputeCommandEncoder> const encoder = [commands computeCommandEncoder];
				[encoder setComputePipelineState:pipeline];
				for( NSUInteger i=0; i<[buffers count]; ++i ) {
					[encoder setBuffer:buffers[i] offset:0 atIndex:i];
				}
				[encoder dispatchThreads:MTLSizeMake( threads, 1, 1 )
					threadsPerThreadgroup:MTLSizeMake( std::min( threads, [pipeline maxTotalThreadsPerThreadgroup] ), 1, 1 )];
				[encoder endEncoding];
				[commands commit];
				[commands waitUntilCompleted];
				if( [commands status] != MTLCommandBufferStatusCompleted ) {
					error = Reason( [commands error] );
					return false;
				}
				return true;
			}

			bool CheckAdd( id<MTLLibrary> library, std::string& error )
			{
				const NSUInteger count = 1000;
				id<MTLDevice> const device = [library device];
				NSMutableArray<id<MTLBuffer> >* const buffers = [NSMutableArray array];
				for( int i=0; i<3; ++i ) {
					[buffers addObject:[device newBufferWithLength:count*sizeof(float) options:MTLResourceStorageModeShared]];
				}
				float* const a = static_cast<float*>( [buffers[0] contents] );
				float* const b = static_cast<float*>( [buffers[1] contents] );
				const float* const sum = static_cast<const float*>( [buffers[2] contents] );
				for( NSUInteger i=0; i<count; ++i ) {
					a[i] = 0.1f * static_cast<float>( i );
					b[i] = 1.0f / static_cast<float>( i + 1 );
				}
				if( !Run( library, @"rise_build_check_add", buffers, count, error ) ) {
					return false;
				}
				for( NSUInteger i=0; i<count; ++i ) {
					if( sum[i] != a[i] + b[i] ) {
						std::ostringstream text;
						text << a[i] << " + " << b[i] << " gave " << sum[i];
						error = text.str();
						return false;
					}
				}
				return true;
			}

			bool CheckMathMode( id<MTLLibrary> library, std::string& error )
			{
				// Arguments and results of BuildCheckMathMode in BuildCheck.h,
				// where a table shows the results of the other math modes.
				const float arguments[4] = { std::numeric_limits<float>::quiet_NaN(), 1e8f, 1.0f,
					std::numeric_limits<float>::infinity() };
				const float relaxed[4] = { 1.0f, 1.0f, 1.0f, 0.0f };
				id<MTLDevice> const device = [library device];
				id<MTLBuffer> const in = [device newBufferWithBytes:arguments length:sizeof(arguments)
					options:MTLResourceStorageModeShared];
				id<MTLBuffer> const out = [device newBufferWithLength:sizeof(relaxed)
					options:MTLResourceStorageModeShared];
				if( !Run( library, @"rise_build_check_math", @[in, out], 1, error ) ) {
					return false;
				}
				const float* const result = static_cast<const float*>( [out contents] );
				if( std::equal( relaxed, relaxed + 4, result ) ) {
					return true;
				}
				std::ostringstream text;
				text << "expected 1 1 1 0, got " << result[0] << " " << result[1] << " " << result[2] << " " << result[3]
					<< " (fast math gives 1 1 0 0, safe math 0 0 1 0)";
				error = text.str();
				return false;
			}

			// The kernels of BuildCheck.metal, for the compiler of macOS.
			const char* const kRunTimeKernels =
				"kernel void rise_build_check_add(\n"
				"	device const float* a [[buffer(0)]],\n"
				"	device const float* b [[buffer(1)]],\n"
				"	device float* sum [[buffer(2)]],\n"
				"	uint i [[thread_position_in_grid]] )\n"
				"{\n"
				"	sum[i] = rcm::BuildCheckAdd( a[i], b[i] );\n"
				"}\n"
				"kernel void rise_build_check_math(\n"
				"	device const float* in [[buffer(0)]],\n"
				"	device rcm::BuildCheckMath& out [[buffer(1)]] )\n"
				"{\n"
				"	out = rcm::BuildCheckMathMode( in[0], in[1], in[2], in[3] );\n"
				"}\n";
		}

		const EmbeddedKernels* GetEmbeddedKernels()
		{
			static const EmbeddedKernels kernels = []() {
				EmbeddedKernels k;
				k.library = rise_kernel_library;
				k.librarySize = static_cast<std::size_t>( rise_kernel_library_end - rise_kernel_library );
				k.headers = rise_kernel_headers;
				k.headerCount = 0;
				while( rise_kernel_headers[k.headerCount].name ) {
					++k.headerCount;
				}
				k.sourceHash = rise_kernel_source_sha256;
				return k;
			}();
			return &kernels;
		}

		bool ExpandKernelIncludes(
			const std::string& source, const std::string& name,
			std::string& expanded, std::string& error )
		{
			// The name stands between quotes in line markers.
			std::string marker = name;
			std::replace_if( marker.begin(), marker.end(), []( const char c ) {
				return c == '"' || c == '\\' || static_cast<unsigned char>( c ) < ' '; }, '_' );
			std::set<std::string> included;
			expanded = "# 1 \"" + marker + "\"\n";
			return Expand( source, marker, included, expanded, error );
		}

		void SetKernelWarningsAreErrors( const bool warningsAreErrors )
		{
			g_warningsAreErrors = warningsAreErrors;
		}

		id<MTLLibrary> LoadKernelLibrary( id<MTLDevice> device, std::string& error )
		{
			// The bytes are part of the binary: nothing to copy, nothing to free.
			const EmbeddedKernels& kernels = *GetEmbeddedKernels();
			dispatch_data_t const data = dispatch_data_create( kernels.library, kernels.librarySize, nil, ^{} );
			NSError* failure = nil;
			id<MTLLibrary> const library = [device newLibraryWithData:data error:&failure];
			if( !library ) {
				error = Reason( failure );
			}
			return library;
		}

		id<MTLLibrary> CompileKernelProgram(
			id<MTLDevice> device, const std::string& source,
			const std::string& name, std::string& error )
		{
			return CompileProgram( device, source, name, g_warningsAreErrors, error );
		}

		bool TryCompileKernelProgram(
			const std::string& source, const std::string& name, std::string& error )
		{
			@autoreleasepool {
				id<MTLDevice> const device = MTLCreateSystemDefaultDevice();
				if( !device ) {
					error = "no Metal device";
					return false;
				}
				return CompileKernelProgram( device, source, name, error ) != nil;
			}
		}

		bool RunKernelBuildCheck( std::string& report )
		{
			bool allPassed = true;
			std::ostringstream lines;
			const auto check = [&]( const bool passed, const std::string& what, const std::string& error ) {
				lines << ( passed ? "ok      " : "FAILED  " ) << what;
				if( !passed ) {
					lines << ": " << error;
					allPassed = false;
				}
				lines << "\n";
				return passed;
			};

			@autoreleasepool {
				const EmbeddedKernels& kernels = *GetEmbeddedKernels();
				const std::string recorded = KernelSourceHashOfBuildIdentity();
				lines << "library of " << kernels.librarySize << " bytes, " << kernels.headerCount
					<< " headers, sources " << kernels.sourceHash << "\n";
				check( recorded == kernels.sourceHash, "the embedded kernels belong to this build",
					"the build identity has " + recorded );

				id<MTLDevice> const device = MTLCreateSystemDefaultDevice();
				if( check( device != nil, "Metal device", "none; a process in a sandbox may not see the GPU" ) ) {
					lines << "        " << [[device name] UTF8String] << "\n";

					const auto checkLibrary = [&]( id<MTLLibrary> library, const std::string& name, const std::string& failure ) {
						if( check( library != nil, name, failure ) ) {
							std::string error;
							check( CheckAdd( library, error ), name + ": adds two buffers", error );
							error.clear();
							check( CheckMathMode( library, error ), name + ": relaxed math", error );
						}
					};

					std::string error;
					id<MTLLibrary> const embedded = LoadKernelLibrary( device, error );
					checkLibrary( embedded, "embedded library", error );

					std::string program;
					for( std::size_t i=0; i<kernels.headerCount; ++i ) {
						program += std::string( "#include \"" ) + kernels.headers[i].name + "\"\n";
					}
					error.clear();
					id<MTLLibrary> const compiled =
						CompileProgram( device, program + kRunTimeKernels, "build check", true, error );
					checkLibrary( compiled, "program compiled at run time", error );
				}
			}
			report = lines.str();
			return allPassed;
		}
	}
}
