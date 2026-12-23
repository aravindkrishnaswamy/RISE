//////////////////////////////////////////////////////////////////////
//
//  BuildCheck.metal - Two small kernels that prove the way from kernel
//    source to result.  See RunKernelBuildCheck in KernelLibrary.h.
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "../kernel/BuildCheck.h"

kernel void rise_build_check_add(
	device const float* a [[buffer(0)]],
	device const float* b [[buffer(1)]],
	device float* sum [[buffer(2)]],
	uint i [[thread_position_in_grid]] )
{
	sum[i] = rcm::BuildCheckAdd( a[i], b[i] );
}

kernel void rise_build_check_math(
	device const float* in [[buffer(0)]],
	device rcm::BuildCheckMath& out [[buffer(1)]] )
{
	out = rcm::BuildCheckMathMode( in[0], in[1], in[2], in[3] );
}
