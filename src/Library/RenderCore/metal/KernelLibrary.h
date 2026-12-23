//////////////////////////////////////////////////////////////////////
//
//  KernelLibrary.h - The GPU kernels that are built into RISE: the
//    compiled library, the text of the kernel headers for programs that
//    are compiled at run time, and a check of both.
//
//    Built on macOS by KernelLibraryMac.mm.  Other platforms link
//    KernelLibraryUnsupported.cpp and have no kernels.
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#ifndef KERNELLIBRARY_
#define KERNELLIBRARY_

#include <cstddef>
#include <string>

#ifdef __OBJC__
#import <Metal/Metal.h>
#endif

namespace RISE
{
	namespace RenderCore
	{
		//! One header of RenderCore/kernel/.
		struct KernelHeader
		{
			const char* name;			//!< File name without folder
			const char* text;			//!< Ends with a zero
			std::size_t size;			//!< Without the zero
		};

		//! What build/scripts/compile_metal.sh prepared and the linker embedded.
		struct EmbeddedKernels
		{
			const unsigned char* library;	//!< A Metal library (.metallib)
			std::size_t librarySize;
			const KernelHeader* headers;	//!< Every header, sorted by name
			std::size_t headerCount;
			const char* sourceHash;			//!< SHA-256 of all kernel sources in hex digits
		};

		//! Returns 0 on platforms without GPU kernels.
		const EmbeddedKernels* GetEmbeddedKernels();

		//! The same hash from the build identity (RendererBuildIdentity.generated.h).
		//! It differs from EmbeddedKernels::sourceHash if a kernel file is
		//! missing from a build list, or if the build embedded an old library.
		//! Defined in Job.cpp, the only file that reads the build identity.
		const char* KernelSourceHashOfBuildIdentity();

		//! Replaces every #include "X.h" by the text of that kernel header,
		//! each header once, and leaves #include <X> to Metal.  Without it
		//! Metal would search the resource folder of the running program.
		//! \param name What compiler messages shall call the source
		//! \return false, with the reason in `error`, if there is no such
		//!         header, if it is included inside #if (conditions are not
		//!         evaluated), or if an #include has another form
		bool ExpandKernelIncludes(
			const std::string& source, const std::string& name,
			std::string& expanded, std::string& error );

		//! Metal does not report the warnings of a program that compiles at
		//! run time.  While this is on, such a program is also checked for
		//! warnings (-Wall -Wextra), and one with warnings fails to compile.
		//! Tests switch it on.  It is off otherwise, because a new version of
		//! macOS may bring new warnings and they must not stop a render.
		void SetKernelWarningsAreErrors( bool warningsAreErrors );

		//! Compiles a program like CompileKernelProgram does, on the default
		//! device, and drops the result.
		bool TryCompileKernelProgram(
			const std::string& source, const std::string& name, std::string& error );

		//! Runs the kernels of BuildCheck.metal, once from the embedded
		//! library and once compiled at run time together with every kernel
		//! header.  Checks the results, the math mode, the warnings and the
		//! hash of the sources.
		//! \param report One line per check
		//! \return true if all checks passed
		bool RunKernelBuildCheck( std::string& report );

#ifdef __OBJC__
		//! The embedded library, ready for pipelines.  Returns nil, with the
		//! reason in `error`, if the device does not accept it.
		id<MTLLibrary> LoadKernelLibrary( id<MTLDevice> device, std::string& error );

		//! Compiles a program that may include kernel headers.  Language
		//! version, math mode and functions are those of the embedded library.
		//! Returns nil, with the compiler's messages in `error`, if it fails.
		id<MTLLibrary> CompileKernelProgram(
			id<MTLDevice> device, const std::string& source,
			const std::string& name, std::string& error );
#endif
	}
}

#endif
