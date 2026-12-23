# How the GPU kernels are built

**Status:** current reference. Package 0.4 of the [plan](../GPU_MIGRATION_PLAN.md) made this.
**Read with:** [architecture](ARCHITECTURE.md), section 2 (one source, three builds).

Numbers here were measured on 2026-12-22 on one Mac: M5 Max, macOS 27.0.1, Xcode 27.1, Metal compiler 32023.921.6.

## 1. From source to binary

```
RenderCore/kernel/*.h      shared headers  --+
RenderCore/metal/*.metal   entry points    --+--> build/scripts/compile_metal.sh
                                                    |
     KernelLibrary.metallib, the headers as text, one hash of all sources
                                                    |
                       RenderCore/metal/KernelLibraryData.S (.incbin)
                                                    |
                               librise.a, rise, rise-sim, RISE-GUI
```

- make and Xcode call the same script and get the same bytes. RISE opens no kernel file at run time.
- `KernelLibrary.h` is the C++ side: the embedded bytes, programs compiled at run time, and a check of both.
- **make** runs the script while it reads the Makefile, like the build identity, and only if an input is newer than the last run. The compiler names the headers with `-MMD`.
- **Xcode** runs it in the script phase "Compile GPU Kernels" of each target that contains the library. The inputs of the phase name the `.metal` files, its dependency file the rest.
- After a kernel source was only touched, the kernels compile again and no other file does. After an edit, `KernelLibraryData.S` is assembled again and `Job.cpp` compiled again: the build identity, which only `Job.cpp` reads, contains the hash of the kernel sources (`RISE_BUILD_KERNEL_SOURCE_SHA256`). `make all` links its programs every time, also when nothing changed.
- **Linux, Android and Windows** compile `KernelLibraryUnsupported.cpp` instead. Every function there says that there are no GPU kernels.
- Without Apple's Metal toolchain the build stops with one line that says how to install it: `xcodebuild -downloadComponent MetalToolchain`.

## 2. Adding a file

| New file | List it in |
|---|---|
| `kernel/X.h` | Xcode: file reference, and the Headers phase of target `rise` as for other headers. make needs no entry |
| `metal/X.metal` | `SRCMETAL` in `build/make/rise/Filelist`. Xcode: file reference, and the inputs of all three script phases. Never a Sources phase: Xcode would compile the file a second time, with its own options |

`BuildParityTest` fails if one of these is missing, also for a file that is in no list at all. Only the Headers phase is not checked.

- A kernel header starts with `#pragma once` and includes only headers of its folder. A `.metal` file includes one of them before anything else. This way the math mode comes before all code. `BuildParityTest` checks the first line of code of every file.
- A kernel header must not have the name of a system header. The app target searches every folder under `src/Library`, and file names ignore case: with a `Math.h` in `kernel/`, Apple's own headers no longer compile. The script refuses such a name.
- No macros with `-D`. Metal's headers have template parameters called `K`, `T` and `N`. Use function constants, or a macro in a kernel header that starts with `RC_` or `RISE_`.

## 3. Math mode

`KernelPlatform.h` starts with `#pragma METAL fp math_mode(relaxed)`. The pragma won against every option we tried: `-ffast-math`, `-fno-fast-math` and all values of `-fmetal-math-mode` offline, all values of `mathMode` at run time. `BuildCheck.h` returns four numbers that show which mode was used. They are the same offline and at run time, and for a mode set by pragma or by option:

| | Fast (default) | Relaxed | Safe |
|---|---:|---:|---:|
| `x == x ? 1 : 0` for a NaN | 1 | 1 | 0 |
| `( 1e8 + 1 ) - 1e8` | 1 | 1 | 0 |
| `isnan( inf * ( 1 - 1 ) )` | 0 | 1 | 1 |
| The same sum in a block with `math_mode(safe)` | 0 | 0 | 0 |

- The first two rows alone do not tell relaxed from fast. The third does: fast math assumes that infinity and NaN do not occur, and turns `inf * ( 1 - 1 )` into 0.
- `isnan` works in all three modes. `x != x` does not: in relaxed math it is right when its result is stored as a number, and wrong inside `if` and `?:`.
- No pragma selects precise functions such as sine and logarithm. The option `-fmetal-math-fp32-functions=precise` is set offline and at run time. A kernel header must not rely on it: it calls the function in `metal::precise::` by name.

## 4. Programs compiled at run time

- `CompileKernelProgram` replaces every `#include "X.h"` by the embedded text of that kernel header. Each header appears once, and compiler messages name the original file and line. A kernel header inside `#if` is refused, because conditions are not evaluated.
- Left alone, Metal would open such a file in the resource folder of the running program: `Contents/Resources` of an app, the program's own folder for a command-line program. It found files nowhere else, not even by an absolute path. RISE must not depend on files there, so every other form of include is refused, except `#include <X>` for Metal's own headers.
- Metal says nothing about warnings if a program compiles. Tests call `SetKernelWarningsAreErrors( true )`. Each program that compiles is then compiled a second time, with `-Wall -Wextra` and a call of a function that does not exist. The linker fails on that call after the compiler has given all warnings, and Metal returns them together with this error. The second compile takes as long as the first, about 1.7 ms for a small program.
- An `#error` or a `#warning` at the end does not do the same: after an error the compiler leaves out its warnings about unused functions and constants.
- The switch is off outside tests. A new version of macOS may bring new warnings, and they must not stop a render.

## 5. Checks

| Check | What it shows |
|---|---|
| `rise --kernel-check` | The embedded library and a program compiled at run time add two buffers and use relaxed math; the embedded hash is the one in the build identity |
| `RISE_GUI_HEADLESS_PROBE=kernels` with `RISE-GUI.app/Contents/MacOS/RISE-GUI` | The same in the app, without a window |
| `MetalKernelBuildTest` | The same in a test, and: the embedded headers equal the files, warnings fail a run-time program, includes are replaced correctly |
| `BuildParityTest` | make and Xcode know every kernel file |
| `tools/metal_arch_check.sh` | Every kernel compiles to native code for all 18 Mac GPUs from the M1 on. It takes under a second for the two kernels of `BuildCheck.metal`. Nothing runs, so it says nothing about results or speed |

`metal_arch_check.sh` makes one pipeline out of each kernel. A kernel with function constants fails there until the script describes its pipeline. This description worked for a kernel with one constant and two linked functions:

```json
{
  "libraries": {
    "paths": [ { "label": "kernels", "path": "KernelLibrary.metallib" } ],
    "specialized_functions": [ {
      "label": "cell5", "function": "alias:kernels#cell",
      "constant_values": [ { "id_type": "FunctionConstantIndex", "id": { "data": 0 },
                             "value_type": "ConstantInt", "value": { "data": 5 } } ] } ]
  },
  "pipelines": { "compute_pipelines": [ {
    "compute_function": "alias:cell5#cell",
    "linked_functions": { "functions": [ "alias:kernels#twice", "alias:kernels#thrice" ] } } ] }
}
```

The format is described in `share/man/man5/metal-pipelines-script.5` of the Metal toolchain (`xcrun -f metal` shows where that is).

A pipeline that is put together at run time can be saved and compiled for another GPU. Add it to an `MTLBinaryArchive`, write the archive to a file, then:

```sh
xcrun metal-source -flatbuffers=json archive.metallib -o parts
xcrun applegpu-nt -arch applegpu_g13g -platform_version macos 27.0 27.0 \
    -N parts/*/descriptor/*.airp-json parts/*/metallib/*.metallib -o out.metallib
```

Save one pipeline per archive. Two versions of one kernel with different constants came out with a single description.

## 6. Traps in the tools

- **Link with `metal`, not with `metallib`.** A library made by the older tool `metallib` has no reflection data: `reflectionForFunctionWithName` returns nothing.
- **`TOOLCHAINS`.** With `TOOLCHAINS=com.apple.dt.toolchain.XcodeDefault` in the environment, `xcrun metal` reports a missing toolchain although it is installed. The script clears the variable.
- **M1 has no 64-bit atomics.** `atomic_max_explicit` on an `atomic_ulong` compiles for M2 and later only. `metal_arch_check.sh` reports it.
