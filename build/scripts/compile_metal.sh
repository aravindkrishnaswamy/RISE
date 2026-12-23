#!/bin/bash
##############################################################################
#
#  compile_metal.sh - Compiles RISE's GPU kernels into one Metal library and
#    writes everything about them that is embedded in RISE.  make and Xcode
#    both call it, so both builds contain the same bytes.
#
#  Usage: compile_metal.sh <output folder> [<file.metal> ...]
#
#    Without file names it compiles the .metal inputs of the Xcode script
#    phase that runs it, or, outside Xcode, every .metal file in
#    src/Library/RenderCore/metal.
#
#  Output folder:
#    KernelLibrary.metallib       the compiled kernels
#    headers/<Name>.h             the shared headers, embedded as text
#    KernelLibrary.generated.inc  included by KernelLibraryData.S; rewritten
#                                 only if something that is embedded changed
#    KernelLibrary.d              what the result depends on, for Xcode
#    KernelLibrary.inputs         the same as a plain list, for make; its date
#                                 is the time at which this script started
#
#    make and Xcode decide when to run the script, from the last two files.
#    They name what the compiler reports with -MMD, and the folder of the
#    shared headers with all its files: the text of every header is embedded,
#    also of one that no .metal file includes.
#
#  More about the build of the kernels: docs/gpu/KERNEL_BUILD.md.
#
#  Do not add macros with -D.  Metal's own headers have template parameters
#  called K, T and N, and a macro of such a name breaks them.  Use function
#  constants, or define a macro in a kernel header, with a name that starts
#  with RC_ or RISE_.
#
##############################################################################

set -euo pipefail

# One order of files everywhere, so that the result is the same everywhere.
export LC_ALL=C

fail()
{
	echo "error: $*" >&2
	exit 1
}

# A path as a dependency file needs it.
quoted()
{
	printf '%s' "$1" | sed 's/ /\\ /g'
}

[ $# -ge 1 ] || fail "usage: compile_metal.sh <output folder> [<file.metal> ...]"
OUT="${1%/}"
shift

CORE="$(dirname "$0")/../../src/Library/RenderCore"

KERNELS=("$@")
if [ ${#KERNELS[@]} -eq 0 ] && [ -n "${SCRIPT_INPUT_FILE_COUNT:-}" ]; then
	for ((i = 0; i < SCRIPT_INPUT_FILE_COUNT; i++)); do
		input="SCRIPT_INPUT_FILE_$i"
		case "${!input}" in *.metal) KERNELS+=("${!input}") ;; esac
	done
	[ ${#KERNELS[@]} -gt 0 ] || fail "the Xcode script phase that runs compile_metal.sh has no .metal file among its inputs"
elif [ ${#KERNELS[@]} -eq 0 ]; then
	KERNELS=("$CORE"/metal/*.metal)
fi

# With this variable xcrun can miss the Metal toolchain although it is there.
# Without it, make and Xcode get the same compiler.
unset TOOLCHAINS

# The toolchain is a separate download, even with Xcode installed.
if ! xcrun --sdk macosx --find metal >/dev/null 2>&1; then
	fail "RISE's GPU kernels need the full Xcode, but the active developer folder is $(xcode-select -p 2>/dev/null || echo unset). Install Xcode, select it with xcode-select, then run: xcodebuild -downloadComponent MetalToolchain"
elif ! answer="$(xcrun --sdk macosx metal --version 2>&1)"; then
	case "$answer" in
		*"missing Metal Toolchain"*) fail "RISE's GPU kernels need Apple's Metal toolchain, which is not installed. Install it with: xcodebuild -downloadComponent MetalToolchain" ;;
		*) fail "Apple's Metal compiler does not start: $answer" ;;
	esac
fi

# The math mode is not set here: KernelPlatform.h sets it for every build.
# The minimum version is the deployment target of the Xcode project.
METAL=(xcrun --sdk macosx metal -std=metal4.1 -mmacosx-version-min=27.0 -fmetal-math-fp32-functions=precise -Wall -Wextra)

mkdir -p "$OUT"
WORK="$(mktemp -d "$OUT/work.XXXXXX")"
trap 'rm -rf "$WORK"' EXIT
touch "$WORK/started"

# The app target in Xcode also searches the folder of the shared headers, and
# file names ignore case: a Math.h there hides <math.h> from its files.
SDK="$(xcrun --sdk macosx --show-sdk-path)"
for header in "$CORE"/kernel/*.h; do
	name="$(basename "$header")"
	[ ! -e "$SDK/usr/include/$name" ] || fail "$header needs another name: the RISE app would include it in place of the system's header"
done

# The sources as they are now: for the hash, and the headers for embedding.
mkdir "$WORK/kernel" "$WORK/metal"
cp "$CORE"/kernel/*.h "$WORK/kernel/"
for kernel in "${KERNELS[@]}"; do
	[ -f "$kernel" ] || fail "$kernel does not exist"
	[ ! -e "$WORK/metal/$(basename "$kernel")" ] || fail "two kernel files are called $(basename "$kernel")"
	cp "$kernel" "$WORK/metal/"
done

pids=()
for kernel in "${KERNELS[@]}"; do
	name="$(basename "$kernel" .metal)"
	"${METAL[@]}" -MMD -MP -MF "$WORK/$name.d" -MQ "$OUT/KernelLibrary.generated.inc" \
		-c "$kernel" -o "$WORK/$name.air" 2>"$WORK/$name.log" &
	pids+=($!)
done
failed=0
for pid in "${pids[@]}"; do
	wait "$pid" || failed=1
done
cat "$WORK"/*.log >&2
if [ $failed -ne 0 ]; then
	echo 'kernel void k() {}' >"$WORK/empty.metal"
	"${METAL[@]}" -c "$WORK/empty.metal" -o "$WORK/empty.air" >/dev/null 2>&1 ||
		fail "this Metal toolchain does not know Metal 4.1, which RISE needs. Install Xcode 27 or later, then run: xcodebuild -downloadComponent MetalToolchain"
	exit 1
fi
# Linked by the same command as in Xcode's own build rule.  The older tool
# `metallib` leaves out what MTLLibrary's reflectionForFunctionWithName reads.
"${METAL[@]}" "$WORK"/*.air -o "$WORK/KernelLibrary.metallib"

# tools/generate_renderer_build_identity_header.py computes the same hash of
# the sources.  By hand, in src/Library/RenderCore:
#   shasum -a 256 kernel/*.h metal/*.metal | shasum -a 256
SOURCE_HASH="$(cd "$WORK" && shasum -a 256 kernel/*.h metal/*.metal | shasum -a 256)"
LIBRARY_HASH="$(shasum -a 256 "$WORK/KernelLibrary.metallib")"
{
	echo "/* Written by build/scripts/compile_metal.sh. */"
	echo "/* KernelLibrary.metallib: ${LIBRARY_HASH%% *} */"
	echo "#define RISE_KERNEL_SOURCE_SHA256 \"${SOURCE_HASH%% *}\""
	(cd "$WORK/kernel" && printf 'RISE_KERNEL_HEADER "%s"\n' *.h)
} >"$WORK/KernelLibrary.generated.inc"

# The two hashes cover everything that is embedded.  If the file is the same,
# nothing needs to be assembled or linked again.  Otherwise it is removed first
# and written last: after an interrupted run it is missing, and that starts the
# next run.
if ! cmp -s "$WORK/KernelLibrary.generated.inc" "$OUT/KernelLibrary.generated.inc"; then
	rm -rf "$OUT/KernelLibrary.generated.inc" "$OUT/headers"
	mv "$WORK/kernel" "$OUT/headers"
	mv -f "$WORK/KernelLibrary.metallib" "$OUT/"
	mv -f "$WORK/KernelLibrary.generated.inc" "$OUT/"
fi

{
	cat "$WORK"/*.d
	quoted "$OUT/KernelLibrary.generated.inc"
	printf ':'
	for input in "$0" "$CORE/kernel" "$CORE"/kernel/*.h; do
		printf ' \\\n  %s' "$(quoted "$input")"
	done
	echo
} >"$WORK/KernelLibrary.dependencies"
mv -f "$WORK/KernelLibrary.dependencies" "$OUT/KernelLibrary.d"

{
	printf '%s\n' "$0" "${KERNELS[@]}" "$CORE/kernel" "$CORE"/kernel/*.h
	sed -n 's/:$//p' "$WORK"/*.d
} >"$WORK/KernelLibrary.inputs"
touch -r "$WORK/started" "$WORK/KernelLibrary.inputs"
mv -f "$WORK/KernelLibrary.inputs" "$OUT/"
