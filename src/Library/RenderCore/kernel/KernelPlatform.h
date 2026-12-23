//////////////////////////////////////////////////////////////////////
//
//  KernelPlatform.h - What differs between the builds of the kernel
//    headers: Metal (FP32), C++ FP64 and C++ FP32.
//
//    Every header in this folder includes this one first, and every
//    .metal file includes a header of this folder first.  Only this one
//    includes a file from outside the folder, the standard library.  The
//    rules for the code are in docs/gpu/ARCHITECTURE.md, section 2.
//
//    A .cpp file gets the FP64 build, or the FP32 build if it defines
//    RISE_KERNEL_FP32 before it includes a kernel header.
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#pragma once

#ifdef __METAL_VERSION__

// Relaxed math for all GPU code.  This pragma overrules the compiler
// options, offline and at run time.  Without it the default is fast math,
// which assumes that infinity and NaN do not occur: inf * ( 1 - 1 ) is 0.
#pragma METAL fp math_mode(relaxed)

#include <metal_stdlib>
#define RC_NS rcm

#else

#include <cmath>
#ifdef RISE_KERNEL_FP32
#define RC_NS rc32
#else
#define RC_NS rc64
#endif

#endif

// Every kernel function is private to the file that compiles it.  RISE has
// files with fast math and files with strict math; with a shared copy the
// linker would keep one of the two for both.
#define RC_FN static inline

namespace RC_NS
{
#if defined( __METAL_VERSION__ ) || defined( RISE_KERNEL_FP32 )
	typedef float Real;
#else
	typedef double Real;
#endif

	RC_FN bool IsNaN( Real x )
	{
#ifdef __METAL_VERSION__
		return metal::isnan( x );
#else
		return std::isnan( x );
#endif
	}
}
