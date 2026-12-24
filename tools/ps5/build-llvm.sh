#!/usr/bin/env bash
# Builds the LLVM libraries RPCS3's recompilers link (LLVM 22.1.8, the version RPCS3's 3rdparty/llvm asks for) into
# <prefix> with its CMake package (lib/cmake/llvm/LLVMConfig.cmake), for RPCS3_PS5_LLVM:
#
#   tools/ps5/build-llvm.sh <prefix>          cross-built for the PS5 (x86_64-sie-ps5)
#   tools/ps5/build-llvm.sh --host <prefix>   the same LLVM for Linux x86-64, for the host harness (tools/ps5/host)
#
# X86 only, static, no tools, tests or optional dependencies (zlib, zstd, libxml2, libedit, libffi, curl), no profiler
# listeners, threads on, assertions off. llvm-tblgen comes from the LLVM release (PS5_LLVM_DIR); the other tablegen
# tools LLVM needs at build time are built natively by LLVM itself. RPCS3's JIT asks for x86_64-unknown-linux-gnu code
# on the PS5 (Utilities/JITLLVM.cpp) and finds the functions that code calls in the symbols the title registers
# (rpcs3/ps5/platform/ps5_llvm_symbols.cpp), never through dlopen(): LLVM is configured without it (HAVE_DLOPEN
# off), on the host too, so the harness resolves symbols exactly as the console does.
#
# Patches (tools/ps5/patches/llvm-*.patch, applied to a copy of the sources next to the build):
#   0001  the PS ABI lays out empty aligned bases differently, which one of LLVM's layout checks does not expect;
#   0002  without dlopen(), the program itself is still a valid library handle (its symbols: AddSymbol()'s);
#   0003  the PS ABI also gives MachineInstr::ExtraInfo (a TrailingObjects user) a smaller size and alignment, so its
#         blocks are 4 bytes short of where their trailing arrays end: MachineFunction leaves 4 bytes after each.
#
# Environment: PS5_LLVM_DIR (the LLVM 22.1.8 release: clang, lld, llvm-tblgen) and PS5_LLVM_SRC, an llvm-project
# 22.1.8 source tree with llvm/ (tools/ps5/setup-toolchain.sh unpacks one); for the PS5 also PS5_PAYLOAD_SDK and
# PS5_LIBCXX_DIR (see buildfiles/ps5/PS5Toolchain.cmake).
#
# Copyright (C) 2026 swordpdf
# SPDX-License-Identifier: GPL-2.0-only

set -euo pipefail

llvm_version=22.1.8

host=0
if [[ ${1-} == --host ]]; then
    host=1
    shift
fi
[[ $# -eq 1 ]] || { echo "usage: $0 [--host] <prefix>" >&2; exit 2; }
prefix=$(mkdir -p -- "$1" && cd -- "$1" && pwd)
repo=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
: "${PS5_LLVM_DIR:?PS5_LLVM_DIR is not set}"
: "${PS5_LLVM_SRC:?PS5_LLVM_SRC is not set (an llvm-project $llvm_version tree with llvm/)}"
if (( ! host )); then
    : "${PS5_PAYLOAD_SDK:?PS5_PAYLOAD_SDK is not set}"
    : "${PS5_LIBCXX_DIR:?PS5_LIBCXX_DIR is not set}"
fi
[[ -f $PS5_LLVM_SRC/llvm/CMakeLists.txt && -d $PS5_LLVM_SRC/llvm/lib ]] ||
    { echo "no llvm/ sources in $PS5_LLVM_SRC" >&2; exit 2; }
[[ -x $PS5_LLVM_DIR/bin/llvm-tblgen ]] || { echo "no llvm-tblgen in $PS5_LLVM_DIR/bin" >&2; exit 2; }

build=${PS5_LLVM_BUILD_DIR:-$prefix.build}
mkdir -p "$build"

# The sources are copied next to the build and patched there, never in place. The stamp lists the patches applied
# (digest and name, in order): a patch added to the series is applied on top of the copy (only the files it touches
# are rebuilt); a changed or removed one makes a fresh copy.
src="$build/src"
stamp="$src/.ps5-patched"
patches=("$repo"/tools/ps5/patches/llvm-*.patch)
wanted=()
for patch in "${patches[@]}"; do
    wanted+=("$(sha256sum <"$patch" | cut -c1-64) $(basename -- "$patch")")
done
applied=()
[[ -f $stamp ]] && mapfile -t applied <"$stamp"
fresh=0
if [[ ! -f $stamp ]] || (( ${#applied[@]} > ${#wanted[@]} )); then
    fresh=1
else
    for i in "${!applied[@]}"; do
        [[ ${applied[i]} == "${wanted[i]}" ]] || { fresh=1; break; }
    done
fi
if (( fresh )); then
    rm -rf "$src"
    mkdir -p "$src"
    for part in llvm cmake third-party; do
        cp -R -- "$PS5_LLVM_SRC/$part" "$src/$part"
    done
    : >"$stamp"
    applied=()
fi
for (( i = ${#applied[@]}; i < ${#wanted[@]}; i++ )); do
    echo "==> [llvm] applying $(basename -- "${patches[i]}")" >&2
    patch -s -p1 -d "$src" <"${patches[i]}"
    printf '%s\n' "${wanted[i]}" >>"$stamp"
done

common=(
    -G Ninja -S "$src/llvm" -B "$build"
    -DCMAKE_BUILD_TYPE=Release
    -DCMAKE_INSTALL_PREFIX="$prefix"
    -DLLVM_TARGETS_TO_BUILD=X86
    -DLLVM_TABLEGEN="$PS5_LLVM_DIR/bin/llvm-tblgen"
    -DLLVM_ENABLE_PROJECTS= -DLLVM_ENABLE_RUNTIMES=
    -DLLVM_BUILD_TOOLS=OFF -DLLVM_INCLUDE_TOOLS=OFF -DLLVM_BUILD_UTILS=OFF -DLLVM_INCLUDE_UTILS=OFF
    -DLLVM_INCLUDE_TESTS=OFF -DLLVM_INCLUDE_EXAMPLES=OFF -DLLVM_INCLUDE_BENCHMARKS=OFF -DLLVM_INCLUDE_DOCS=OFF
    -DLLVM_ENABLE_BINDINGS=OFF -DLLVM_ENABLE_OCAMLDOC=OFF
    -DLLVM_BUILD_LLVM_DYLIB=OFF -DLLVM_LINK_LLVM_DYLIB=OFF -DBUILD_SHARED_LIBS=OFF
    -DLLVM_ENABLE_PIC=ON -DLLVM_ENABLE_THREADS=ON -DLLVM_ENABLE_ASSERTIONS=OFF
    -DLLVM_ENABLE_ZLIB=OFF -DLLVM_ENABLE_ZSTD=OFF -DLLVM_ENABLE_LIBXML2=OFF -DLLVM_ENABLE_LIBEDIT=OFF
    -DLLVM_ENABLE_LIBPFM=OFF -DLLVM_ENABLE_FFI=OFF -DLLVM_ENABLE_CURL=OFF -DLLVM_ENABLE_HTTPLIB=OFF
    -DLLVM_ENABLE_BACKTRACES=OFF -DLLVM_ENABLE_CRASH_OVERRIDES=OFF -DLLVM_ENABLE_CRASH_DUMPS=OFF
    -DLLVM_USE_INTEL_JITEVENTS=OFF -DLLVM_USE_PERF=OFF -DLLVM_USE_OPROFILE=OFF
    -DLLVM_ENABLE_WARNINGS=OFF
    # No dlopen(): the JIT's symbols are the ones RPCS3 registers (patch 0002). Set, the configure check is skipped.
    -DHAVE_DLOPEN=OFF
)

if (( host )); then
    echo "==> [llvm] configuring LLVM $llvm_version (X86) for the Linux host in $build" >&2
    cmake "${common[@]}" \
        -DCMAKE_C_COMPILER="$PS5_LLVM_DIR/bin/clang" \
        -DCMAKE_CXX_COMPILER="$PS5_LLVM_DIR/bin/clang++" \
        -DCMAKE_AR="$PS5_LLVM_DIR/bin/llvm-ar" -DCMAKE_RANLIB="$PS5_LLVM_DIR/bin/llvm-ranlib" \
        -DLLVM_USE_LINKER=lld \
        >"$build/configure.log" 2>&1 || { tail -n 40 "$build/configure.log" >&2; exit 1; }
else
    # LLVM's configuration links its checks with -lm (a Unix has a libm); the console's math functions are in libc,
    # so an empty libm lets the checks answer for the functions themselves.
    empty_libs="$build/ps5-empty-libs"
    mkdir -p "$empty_libs"
    "$PS5_LLVM_DIR/bin/llvm-ar" rc "$empty_libs/libm.a"

    echo "==> [llvm] configuring LLVM $llvm_version (X86) for x86_64-sie-ps5 in $build" >&2
    cmake "${common[@]}" \
        -DCMAKE_TOOLCHAIN_FILE="$repo/buildfiles/ps5/PS5Toolchain.cmake" \
        -DCMAKE_C_FLAGS="-ffunction-sections -fdata-sections" \
        -DCMAKE_CXX_FLAGS="-ffunction-sections -fdata-sections" \
        -DCMAKE_EXE_LINKER_FLAGS="-L$empty_libs" \
        -DLLVM_HOST_TRIPLE=x86_64-sie-ps5 \
        -DLLVM_DEFAULT_TARGET_TRIPLE=x86_64-sie-ps5 \
        >"$build/configure.log" 2>&1 || { tail -n 40 "$build/configure.log" >&2; exit 1; }
fi

grep -q '^/\* #undef HAVE_DLOPEN \*/' "$build/include/llvm/Config/config.h" ||
    { echo "==> [llvm] HAVE_DLOPEN is still set in $build/include/llvm/Config/config.h" >&2; exit 1; }

# Only the libraries, their headers and the CMake package are built and installed: LLVM's own programs (the
# tablegen tools and the like) would be programs for the console, which nothing here runs, and do not link there
# (they need what the title's link provides: emulated TLS, a few libc functions).
echo "==> [llvm] building" >&2
cmake --build "$build" --target install-llvm-libraries install-llvm-headers install-cmake-exports \
    >"$build/build.log" 2>&1 || {
    grep -E -A 12 "^FAILED:" "$build/build.log" | grep -E "FAILED:|error:|note:" | head -n 60 >&2
    echo "==> [llvm] build failed; the whole log is $build/build.log" >&2
    exit 1
}
printf '%s %s\n' "$llvm_version" "$( ((host)) && echo host || echo ps5)" >"$prefix/.ps5-llvm-version"
echo "==> [llvm] installed LLVM $llvm_version ($( ((host)) && echo "Linux host" || echo PS5)) in $prefix" >&2
