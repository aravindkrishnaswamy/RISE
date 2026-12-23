//////////////////////////////////////////////////////////////////////
//
//  KernelLibraryData.S - Embeds the compiled GPU kernels, and the text
//    of the kernel headers, in the binary.  KernelLibraryMac.mm reads
//    them, so no file is looked up at run time.
//
//    build/scripts/compile_metal.sh writes the include file and
//    everything that .incbin reads.
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

// One entry of the table rise_kernel_headers: name, text, size of the text.
// The text ends with a zero that the size does not count.
	.macro RISE_KERNEL_HEADER file
	.section __TEXT,__const
Lheader_name\@:
	.asciz "\file"
Lheader_text\@:
	.incbin "headers/\file"
Lheader_end\@:
	.byte 0
	.section __DATA,__const
	.quad Lheader_name\@, Lheader_text\@, Lheader_end\@ - Lheader_text\@
	.endm

	.section __TEXT,__const
	.p2align 4
	.private_extern _rise_kernel_library
	.globl _rise_kernel_library
_rise_kernel_library:
	.incbin "KernelLibrary.metallib"
	.private_extern _rise_kernel_library_end
	.globl _rise_kernel_library_end
_rise_kernel_library_end:
	.byte 0

	.section __DATA,__const
	.p2align 3
	.private_extern _rise_kernel_headers
	.globl _rise_kernel_headers
_rise_kernel_headers:
#include "KernelLibrary.generated.inc"
	.section __DATA,__const
	.quad 0, 0, 0

	.section __TEXT,__const
	.private_extern _rise_kernel_source_sha256
	.globl _rise_kernel_source_sha256
_rise_kernel_source_sha256:
	.asciz RISE_KERNEL_SOURCE_SHA256
