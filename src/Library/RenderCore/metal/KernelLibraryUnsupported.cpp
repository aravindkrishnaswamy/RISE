//////////////////////////////////////////////////////////////////////
//
//  KernelLibraryUnsupported.cpp - KernelLibrary.h on platforms without
//    Metal: there are no GPU kernels, and every function says so.
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "KernelLibrary.h"

namespace RISE
{
	namespace RenderCore
	{
		namespace
		{
			const char* const kNoKernels =
				"this build of RISE has no GPU kernels: Metal is not available on this platform";
		}

		const EmbeddedKernels* GetEmbeddedKernels()
		{
			return 0;
		}

		bool ExpandKernelIncludes(
			const std::string&, const std::string&,
			std::string& expanded, std::string& error )
		{
			expanded.clear();
			error = kNoKernels;
			return false;
		}

		void SetKernelWarningsAreErrors( bool )
		{
		}

		bool TryCompileKernelProgram(
			const std::string&, const std::string&, std::string& error )
		{
			error = kNoKernels;
			return false;
		}

		bool RunKernelBuildCheck( std::string& report )
		{
			report = std::string( kNoKernels ) + "\n";
			return false;
		}
	}
}
