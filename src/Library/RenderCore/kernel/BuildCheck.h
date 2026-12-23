//////////////////////////////////////////////////////////////////////
//
//  BuildCheck.h - Functions that show how a kernel was compiled.
//    KernelLibraryMac.mm runs them from the library that the build made
//    and from a program compiled at run time.
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#pragma once

#include "KernelPlatform.h"

namespace RC_NS
{
	RC_FN Real BuildCheckAdd( Real a, Real b )
	{
		return a + b;
	}

	// Four numbers that tell the math modes of Metal apart, as measured
	// offline and at run time (docs/gpu/KERNEL_BUILD.md):
	//
	//                                             fast  relaxed  safe
	//   selfEqual     x == x ? 1 : 0 for a NaN      1      1       0
	//   reorderedSum  ( 1e8 + 1 ) - 1e8             1      1       0
	//   nanFound      isnan( inf * ( 1 - 1 ) )      0      1       1
	//   strictSum     as reorderedSum, in a         0      0       0
	//                 block with safe math
	struct BuildCheckMath
	{
		Real selfEqual;
		Real reorderedSum;
		Real nanFound;
		Real strictSum;
	};

	RC_FN Real BuildCheckStrictSum( Real a, Real b )
	{
#ifdef __METAL_VERSION__
#pragma METAL fp math_mode(safe)
#endif
		return ( a + b ) - a;
	}

	// The arguments must be a NaN, 1e8, 1 and infinity.  They have to come
	// from a buffer, so that the compiler does not know them.
	RC_FN BuildCheckMath BuildCheckMathMode( Real notANumber, Real large, Real one, Real infinity )
	{
		BuildCheckMath result;
		result.selfEqual = notANumber == notANumber ? Real( 1 ) : Real( 0 );
		result.reorderedSum = ( large + one ) - large;
		result.nanFound = IsNaN( infinity * ( one - one ) ) ? Real( 1 ) : Real( 0 );
		result.strictSum = BuildCheckStrictSum( large, one );
		return result;
	}
}
