#!/usr/bin/env bash
# The host-side libraries RADV-PS5's build needs, built from source: LLVM and Clang 22, SPIRV-Tools and the
# SPIRV-LLVM-Translator.
#
#   tools/ps5/build-clc-tools.sh <prefix>
#
# Why: Mesa (PS5_Mesa, which PS5_Vulkan/tools/build-radv.sh builds) compiles OpenCL C kernels at build time with two
# programs it builds for the build machine, mesa_clc and vtn_bindgen2, and those link LLVM, Clang, SPIRV-Tools and the
# SPIRV-LLVM-Translator (docs/PS5_VULKAN_GAP.md). A developer machine has them as -dev packages. The cloud workspace
# this port is built in cannot install packages, and the LLVM release tarball ships programs but no libraries or
# headers, so they are built here. Nothing of this goes to the console.
#
# What is installed in <prefix>:
#   LLVM 22.1.8 and Clang: X86 only, one libLLVM-22.so and one libclang-cpp.so, llvm-config, the headers, the CMake
#     packages and Clang's resource headers (opencl-c.h is read from them at run time). No other tool, no tests.
#   SPIRV-Headers, SPIRV-Tools (static, with the linker and the optimiser) and the SPIRV-LLVM-Translator 22.1.x
#     (static libLLVMSPIRVLib), each with its pkg-config file.
#   env.sh: source it before running build-radv.sh (PATH, PKG_CONFIG_PATH, LD_LIBRARY_PATH).
# The build tree is <prefix>.build; it holds several GB and can go once the script has finished.
#
# Every stage leaves a stamp in <prefix>/.stamps and is skipped on the next run, so a container restart costs at most
# the ninja edges in flight. Each stage's log is <prefix>.build/<stage>.log.
#
# Environment (all optional):
#   PS5_LLVM_DIR   the LLVM 22.1.8 release (clang, lld, llvm-ar), used as the host compiler; else the system's
#   PS5_LLVM_SRC   an llvm-project 22.1.8 tree with llvm/, cmake/, third-party/ and clang/; else it is unpacked from
#                  PS5_LLVM_TARBALL (llvm-project-22.1.8.src.tar.xz) or downloaded from the LLVM release page
#   JOBS           parallel jobs (default: the number of cores)
#
# Copyright (C) 2026 swordpdf
# SPDX-License-Identifier: GPL-2.0-only

set -euo pipefail

llvm_version=22.1.8
translator_tag=v22.1.6      # SPIRV-LLVM-Translator's release for LLVM 22.1 (its version must be 22.1.x)
spirv_tools_tag=v2026.3     # Mesa wants 2024.1 or later with the linker's SetAllowPtrTypeMismatch

[[ $# -eq 1 ]] || { echo "usage: $0 <prefix>" >&2; exit 2; }
prefix=$(mkdir -p -- "$1" && cd -- "$1" && pwd)
build=$prefix.build
stamps=$prefix/.stamps
jobs=${JOBS:-$(nproc)}
mkdir -p "$build" "$stamps"

log() { printf '==> [clc-tools] %s\n' "$*" >&2; }
stage_done() { [[ -f $stamps/$1 ]]; }
stage_ok() { date -u +%FT%TZ >"$stamps/$1"; }
fail() { log "$1 failed; the log is $build/$1.log"; tail -n 30 "$build/$1.log" >&2 || true; exit 1; }

cc=cc cxx=c++ extra=()
if [[ -n ${PS5_LLVM_DIR-} && -x $PS5_LLVM_DIR/bin/clang ]]; then
    cc=$PS5_LLVM_DIR/bin/clang cxx=$PS5_LLVM_DIR/bin/clang++
    extra=(-DCMAKE_AR="$PS5_LLVM_DIR/bin/llvm-ar" -DCMAKE_RANLIB="$PS5_LLVM_DIR/bin/llvm-ranlib"
           -DLLVM_USE_LINKER=lld)
    export PATH="$PS5_LLVM_DIR/bin:$PATH"
fi

# ---- sources ------------------------------------------------------------------------------------------------------
src=${PS5_LLVM_SRC-}
if [[ -z $src ]]; then
    src=$build/llvm-project-$llvm_version.src
fi
if [[ ! -f $src/llvm/CMakeLists.txt || ! -f $src/clang/CMakeLists.txt ]]; then
    tarball=${PS5_LLVM_TARBALL-$build/llvm-project-$llvm_version.src.tar.xz}
    if [[ ! -s $tarball ]]; then
        url=https://github.com/llvm/llvm-project/releases/download/llvmorg-$llvm_version/llvm-project-$llvm_version.src.tar.xz
        log "downloading $url"
        for _ in $(seq 1 30); do
            curl -sSL --retry 2 -C - -o "$tarball" "$url" && break || sleep 3
        done
    fi
    log "unpacking llvm, clang, cmake and third-party from $tarball"
    d=llvm-project-$llvm_version.src
    mkdir -p "$(dirname -- "$src")"
    tar -xJf "$tarball" -C "$(dirname -- "$src")" --exclude="$d/llvm/test" --exclude="$d/clang/test" \
        --exclude="$d/clang/docs" --exclude="$d/llvm/docs" --exclude="$d/clang/unittests" \
        --exclude="$d/llvm/unittests" --exclude="$d/clang/www" \
        "$d/llvm" "$d/clang" "$d/cmake" "$d/third-party"
    [[ $(dirname -- "$src")/$d == "$src" ]] || { rm -rf "$src"; mv "$(dirname -- "$src")/$d" "$src"; }
fi
[[ -f $src/clang/CMakeLists.txt && -f $src/llvm/CMakeLists.txt && -d $src/cmake && -d $src/third-party ]] ||
    { echo "$src is not an llvm-project tree with llvm, clang, cmake and third-party" >&2; exit 2; }

# ---- LLVM + Clang -------------------------------------------------------------------------------------------------
if ! stage_done llvm; then
    log "configuring LLVM $llvm_version and Clang (X86, shared libraries) in $build/llvm"
    # -O1: mesa_clc compiles a handful of kernels once per Mesa build; the compile time of LLVM is what matters.
    cmake -G Ninja -S "$src/llvm" -B "$build/llvm" \
        -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$prefix" \
        -DCMAKE_C_COMPILER="$cc" -DCMAKE_CXX_COMPILER="$cxx" "${extra[@]}" \
        -DCMAKE_C_FLAGS_RELEASE="-O1 -DNDEBUG" -DCMAKE_CXX_FLAGS_RELEASE="-O1 -DNDEBUG" \
        -DLLVM_ENABLE_PROJECTS=clang -DLLVM_ENABLE_RUNTIMES= -DLLVM_TARGETS_TO_BUILD=X86 \
        -DLLVM_BUILD_LLVM_DYLIB=ON -DLLVM_LINK_LLVM_DYLIB=ON -DCLANG_LINK_CLANG_DYLIB=ON \
        -DLLVM_ENABLE_RTTI=OFF -DLLVM_ENABLE_EH=OFF -DLLVM_ENABLE_ASSERTIONS=OFF \
        -DLLVM_INCLUDE_TESTS=OFF -DLLVM_INCLUDE_EXAMPLES=OFF -DLLVM_INCLUDE_BENCHMARKS=OFF -DLLVM_INCLUDE_DOCS=OFF \
        -DCLANG_INCLUDE_TESTS=OFF -DCLANG_INCLUDE_DOCS=OFF -DCLANG_BUILD_TOOLS=OFF \
        -DCLANG_ENABLE_ARCMT=OFF -DCLANG_ENABLE_STATIC_ANALYZER=OFF -DCLANG_ENABLE_OBJC_REWRITER=OFF \
        -DLLVM_ENABLE_BINDINGS=OFF -DLLVM_ENABLE_OCAMLDOC=OFF -DLLVM_ENABLE_WARNINGS=OFF \
        -DLLVM_ENABLE_ZLIB=OFF -DLLVM_ENABLE_ZSTD=OFF -DLLVM_ENABLE_LIBXML2=OFF -DLLVM_ENABLE_LIBEDIT=OFF \
        -DLLVM_ENABLE_LIBPFM=OFF -DLLVM_ENABLE_FFI=OFF -DLLVM_ENABLE_CURL=OFF -DLLVM_ENABLE_HTTPLIB=OFF \
        -DLLVM_ENABLE_TERMINFO=OFF -DLLVM_ENABLE_PIC=ON -DLLVM_ENABLE_THREADS=ON \
        -DLLVM_PARALLEL_LINK_JOBS=1 \
        -DLLVM_DISTRIBUTION_COMPONENTS="LLVM;llvm-config;llvm-headers;cmake-exports;clang-cpp;clang-headers;clang-resource-headers;clang-cmake-exports" \
        >"$build/llvm.log" 2>&1 || fail llvm
    log "building LLVM and Clang with $jobs jobs (hours on 2 cores)"
    cmake --build "$build/llvm" -j "$jobs" --target install-distribution >>"$build/llvm.log" 2>&1 || {
        grep -E -A 12 "^FAILED:" "$build/llvm.log" | grep -E "FAILED:|error:|note:" | head -n 40 >&2 || true
        fail llvm
    }
    [[ -x $prefix/bin/llvm-config ]] || { log "no llvm-config was installed"; fail llvm; }
    stage_ok llvm
fi
export PATH="$prefix/bin:$PATH"
export LD_LIBRARY_PATH="$prefix/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
[[ $(llvm-config --version) == "$llvm_version" ]] || { echo "llvm-config says $(llvm-config --version)" >&2; exit 1; }

# ---- SPIRV-Headers, SPIRV-Tools, SPIRV-LLVM-Translator ------------------------------------------------------------
fetch() {   # fetch <url> <ref> <dir>: a shallow checkout of a tag, a branch or a commit
    local url=$1 ref=$2 dir=$3
    [[ -d $dir/.git ]] && return 0
    rm -rf "$dir"
    git init -q "$dir"
    git -C "$dir" remote add origin "$url"
    local n
    for n in 1 2 3 4 5; do
        git -C "$dir" fetch -q --depth 1 origin "$ref" && break
        [[ $n -lt 5 ]] || { echo "could not fetch $ref of $url" >&2; exit 1; }
        sleep 3
    done
    git -C "$dir" checkout -q FETCH_HEAD
}

if ! stage_done spirv-sources; then
    log "fetching SPIRV-LLVM-Translator $translator_tag and SPIRV-Tools $spirv_tools_tag"
    fetch https://github.com/KhronosGroup/SPIRV-LLVM-Translator "refs/tags/$translator_tag" "$build/translator-src"
    fetch https://github.com/KhronosGroup/SPIRV-Tools "refs/tags/$spirv_tools_tag" "$build/spirv-tools-src"
    # Each takes the SPIRV-Headers revision it records.
    th=$(tr -d '[:space:]' <"$build/translator-src/spirv-headers-tag.conf")
    sh=$(sed -n "s/.*'spirv_headers_revision': *'\\([0-9a-f]*\\)'.*/\\1/p" "$build/spirv-tools-src/DEPS" | head -n 1)
    [[ -n $th && -n $sh ]] || { echo "no SPIRV-Headers revision in the Translator's or SPIRV-Tools' files" >&2; exit 1; }
    fetch https://github.com/KhronosGroup/SPIRV-Headers "$th" "$build/spirv-headers-translator"
    fetch https://github.com/KhronosGroup/SPIRV-Headers "$sh" "$build/spirv-headers-tools"
    stage_ok spirv-sources
fi

if ! stage_done spirv-tools; then
    log "building SPIRV-Tools $spirv_tools_tag"
    cmake -G Ninja -S "$build/spirv-tools-src" -B "$build/spirv-tools" \
        -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$prefix" -DCMAKE_INSTALL_LIBDIR=lib \
        -DCMAKE_C_COMPILER="$cc" -DCMAKE_CXX_COMPILER="$cxx" "${extra[@]}" \
        -DSPIRV-Headers_SOURCE_DIR="$build/spirv-headers-tools" \
        -DSPIRV_SKIP_TESTS=ON -DSPIRV_SKIP_EXECUTABLES=ON -DSPIRV_WERROR=OFF \
        -DBUILD_SHARED_LIBS=OFF -DSPIRV_TOOLS_BUILD_STATIC=ON -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
        >"$build/spirv-tools.log" 2>&1 || fail spirv-tools
    cmake --build "$build/spirv-tools" -j "$jobs" --target install >>"$build/spirv-tools.log" 2>&1 || fail spirv-tools
    # The pkg-config file upstream installs names only libSPIRV-Tools; Mesa also needs the linker and the optimiser.
    mkdir -p "$prefix/lib/pkgconfig"
    ver=${spirv_tools_tag#v}
    cat >"$prefix/lib/pkgconfig/SPIRV-Tools.pc" <<EOF
prefix=$prefix
libdir=\${prefix}/lib
includedir=\${prefix}/include

Name: SPIRV-Tools
Description: Tools for SPIR-V (static: the linker, the optimiser and the core)
Version: ${ver%%.rc*}
URL: https://github.com/KhronosGroup/SPIRV-Tools
Libs: -L\${libdir} -lSPIRV-Tools-link -lSPIRV-Tools-opt -lSPIRV-Tools -lstdc++ -lm
Cflags: -I\${includedir}
EOF
    stage_ok spirv-tools
fi

if ! stage_done translator; then
    log "building SPIRV-LLVM-Translator $translator_tag"
    cmake -G Ninja -S "$build/translator-src" -B "$build/translator" \
        -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$prefix" -DCMAKE_INSTALL_LIBDIR=lib \
        -DCMAKE_C_COMPILER="$cc" -DCMAKE_CXX_COMPILER="$cxx" "${extra[@]}" \
        -DLLVM_DIR="$prefix/lib/cmake/llvm" \
        -DLLVM_EXTERNAL_SPIRV_HEADERS_SOURCE_DIR="$build/spirv-headers-translator" \
        -DBUILD_SHARED_LIBS=OFF -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
        -DLLVM_SPIRV_INCLUDE_TESTS=OFF -DLLVM_INCLUDE_TESTS=OFF \
        >"$build/translator.log" 2>&1 || fail translator
    cmake --build "$build/translator" -j "$jobs" --target install >>"$build/translator.log" 2>&1 || fail translator
    stage_ok translator
fi

# ---- the environment for build-radv.sh ----------------------------------------------------------------------------
cat >"$prefix/env.sh" <<EOF
# Source this before tools/build-radv.sh: the LLVM, Clang, SPIRV-Tools and Translator that build-clc-tools.sh built.
export PATH="$prefix/bin:\$PATH"
export PKG_CONFIG_PATH="$prefix/lib/pkgconfig:$prefix/share/pkgconfig\${PKG_CONFIG_PATH:+:\$PKG_CONFIG_PATH}"
export LD_LIBRARY_PATH="$prefix/lib\${LD_LIBRARY_PATH:+:\$LD_LIBRARY_PATH}"
export CMAKE_PREFIX_PATH="$prefix\${CMAKE_PREFIX_PATH:+:\$CMAKE_PREFIX_PATH}"
EOF
log "done: source $prefix/env.sh"
