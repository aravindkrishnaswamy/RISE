#!/bin/bash
##############################################################################
#
#  metal_arch_check.sh - Compiles the GPU kernels in this checkout to the
#    native code of every Mac GPU from the M1 on, with Apple's offline
#    compiler.  It finds kernels that a GPU cannot run at all.  Nothing runs
#    here, so it says nothing about results or speed on those GPUs.
#
#  Usage: tools/metal_arch_check.sh
#
#    Exit status 0 if every kernel compiles for every GPU without a message.
#
#    Each kernel makes one pipeline.  A kernel with function constants or
#    linked functions fails here until the script below also gives their
#    values or names.  How to do that, also for a pipeline that is put
#    together at run time: docs/gpu/KERNEL_BUILD.md, section 5.
#
##############################################################################

set -euo pipefail

# The minimum version in build/scripts/compile_metal.sh.
MACOS=27.0
FIRST_GPU=applegpu_g13g

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

"$ROOT/build/scripts/compile_metal.sh" "$WORK/library"
LIBRARY="$WORK/library/KernelLibrary.metallib"
NT="$(xcrun --sdk macosx --find applegpu-nt)"

GPUS="$("$NT" -available-archs macos $MACOS)"
case " $GPUS " in
	*" $FIRST_GPU "*) ;;
	*) echo "error: this toolchain does not compile for $FIRST_GPU (M1), only for: $GPUS" >&2; exit 1 ;;
esac

# Kernels only; the library may also contain visible and intersection functions.
KERNELS="$(xcrun --sdk macosx metal-objdump --metallib --reflection "$LIBRARY" | awk '
	/"node_type"/      { kernel = /"KernelFunction"/ }
	kernel && /"name"/ { gsub( /[",]/, "" ); print $2; kernel = 0 }')"
[ -n "$KERNELS" ] || { echo "error: found no kernel in the library" >&2; exit 1; }

for kernel in $KERNELS; do
	cat >"$WORK/$kernel.mtlp-json" <<-END
		{
			"libraries": { "paths": [ { "label": "kernels", "path": "$LIBRARY" } ] },
			"pipelines": { "compute_pipelines": [ { "compute_function": "alias:kernels#$kernel" } ] }
		}
	END
done

for gpu in $GPUS; do
	for kernel in $KERNELS; do
		out="$WORK/$gpu.$kernel"
		"$NT" -arch "$gpu" -platform_version macos $MACOS $MACOS -N "$WORK/$kernel.mtlp-json" \
			"$LIBRARY" -o "$out.native" >"$out.log" 2>&1 || echo "exit status $?" >>"$out.log"
	done &
done
wait

failed=0
for kernel in $KERNELS; do
	smallest=
	for gpu in $GPUS; do
		out="$WORK/$gpu.$kernel"
		if [ -s "$out.log" ] || [ ! -s "$out.native" ]; then
			failed=1
			echo "FAILED $kernel for $gpu"
			sed 's/^/    /' "$out.log"
			continue
		fi
		size=$(stat -f %z "$out.native")
		[ -n "$smallest" ] || { smallest=$size; largest=$size; }
		[ $size -ge $smallest ] || smallest=$size
		[ $size -le $largest ] || largest=$size
	done
	[ -z "$smallest" ] || printf '%-40s native libraries of %d to %d bytes\n' "$kernel" $smallest $largest
done
if [ $failed -ne 0 ]; then
	echo "error: not every kernel compiles for every Mac GPU" >&2
	exit 1
fi
echo "$(echo $KERNELS | wc -w | tr -d ' ') kernels compile for all $(echo $GPUS | wc -w | tr -d ' ') Mac GPUs:" $(printf '%s\n' $GPUS | sort)
