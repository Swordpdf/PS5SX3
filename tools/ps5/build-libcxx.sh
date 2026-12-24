#!/usr/bin/env bash
# Builds libc++, libc++abi and libunwind for the PS5 (x86_64-sie-ps5) into a prefix of their own.
#
# RPCS3 needs a C++23 standard library newer than the libc++ 18 the payload SDK ships (std::ranges::contains is
# libc++ 19, for one). This follows the SDK's own recipe (PS5_PayloadSDK/libcxx.sh: static libraries, RTTI and
# exceptions available, libunwind in baremetal mode, which finds unwind tables through the __eh_frame_* symbols
# the title linker script defines) with the LLVM release the host compiler comes from. The SDK is not modified.
#
#   tools/ps5/build-libcxx.sh <prefix>
#
# Environment: PS5_PAYLOAD_SDK, PS5_LLVM_DIR (see buildfiles/ps5/PS5Toolchain.cmake), and optionally
# PS5_LLVM_SRC, an unpacked llvm-project source tree; without it the release source archive is downloaded and
# checked against its SHA-256.
set -euo pipefail

llvm_version=22.1.8
llvm_src_sha256=922f1817a0df7b1489272d18134ee0087a8b068828f87ac63b9861b1a9965888
llvm_src_url=https://github.com/llvm/llvm-project/releases/download/llvmorg-$llvm_version/llvm-project-$llvm_version.src.tar.xz

[[ $# -eq 1 ]] || { echo "usage: $0 <prefix>" >&2; exit 2; }
prefix=$(mkdir -p -- "$1" && cd -- "$1" && pwd)
repo=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
: "${PS5_PAYLOAD_SDK:?PS5_PAYLOAD_SDK is not set}"
: "${PS5_LLVM_DIR:?PS5_LLVM_DIR is not set}"

have_version=$("$PS5_LLVM_DIR/bin/clang" --version | sed -n 's/.*clang version \([0-9.]*\).*/\1/p' | head -n1)
if [[ $have_version != "$llvm_version" ]]; then
    echo "==> [libcxx] note: clang is $have_version, the runtimes are $llvm_version" >&2
fi

work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT

# The parts of llvm-project the runtimes build reads, copied so that the PS5 patches never touch the caller's tree.
parts=(runtimes cmake libcxx libcxxabi libunwind libc llvm/cmake llvm/utils/llvm-lit third-party)
src=$work/llvm-project
mkdir -p "$src"
if [[ -n ${PS5_LLVM_SRC:-} ]]; then
    for part in "${parts[@]}"; do
        mkdir -p "$src/$(dirname -- "$part")"
        cp -R -- "$PS5_LLVM_SRC/$part" "$src/$part"
    done
else
    archive=$work/llvm-project.src.tar.xz
    echo "==> [libcxx] downloading llvm-project $llvm_version sources" >&2
    curl -sSL --retry 3 -o "$archive" "$llvm_src_url"
    printf '%s  %s\n' "$llvm_src_sha256" "$archive" | sha256sum --check --strict >/dev/null
    tar -xJf "$archive" -C "$src" --strip-components=1 "${parts[@]/#/llvm-project-$llvm_version.src/}"
    rm -f -- "$archive"
fi
for patch in "$repo"/tools/ps5/patches/libcxx-*.patch; do
    patch -s -p1 -d "$src" <"$patch"
done
[[ -f $src/runtimes/CMakeLists.txt ]] || { echo "no llvm-project runtimes in $src" >&2; exit 2; }

export PS5_LIBCXX_DIR=none
echo "==> [libcxx] configuring libunwind, libc++abi and libc++ $llvm_version for x86_64-sie-ps5" >&2
cmake -G Ninja -S "$src/runtimes" -B "$work/build" \
    -DCMAKE_TOOLCHAIN_FILE="$repo/buildfiles/ps5/PS5Toolchain.cmake" \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX="$prefix" \
    -DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY \
    -DCMAKE_C_FLAGS="-ffunction-sections -fdata-sections" \
    -DCMAKE_CXX_FLAGS="-nostdlib++ -ffunction-sections -fdata-sections" \
    -DLLVM_ENABLE_RUNTIMES="libunwind;libcxxabi;libcxx" \
    -DLLVM_INCLUDE_TESTS=OFF -DLLVM_INCLUDE_DOCS=OFF \
    -DLIBCXX_INCLUDE_TESTS=OFF -DLIBCXX_INCLUDE_BENCHMARKS=OFF \
    -DLIBCXXABI_INCLUDE_TESTS=OFF -DLIBUNWIND_INCLUDE_TESTS=OFF \
    -DLIBCXX_ENABLE_STATIC=ON -DLIBCXX_ENABLE_SHARED=OFF \
    -DLIBCXX_ENABLE_RTTI=ON -DLIBCXX_ENABLE_EXCEPTIONS=ON -DLIBCXX_ENABLE_THREADS=ON \
    -DLIBCXX_ENABLE_ABI_LINKER_SCRIPT=OFF -DLIBCXX_CXX_ABI=libcxxabi \
    -DLIBCXX_ENABLE_TIME_ZONE_DATABASE=OFF \
    -DLIBCXX_HAS_PTHREAD_LIB=OFF -DLIBCXX_HAS_RT_LIB=OFF -DLIBCXX_HAS_ATOMIC_LIB=OFF \
    -DLIBCXX_HARDENING_MODE=none \
    -DLIBCXXABI_ENABLE_STATIC=ON -DLIBCXXABI_ENABLE_SHARED=OFF \
    -DLIBCXXABI_ENABLE_EXCEPTIONS=ON -DLIBCXXABI_ENABLE_THREADS=ON \
    -DLIBCXXABI_USE_LLVM_UNWINDER=ON -DLIBCXXABI_USE_COMPILER_RT=OFF \
    -DLIBUNWIND_ENABLE_STATIC=ON -DLIBUNWIND_ENABLE_SHARED=OFF \
    -DLIBUNWIND_ENABLE_THREADS=ON -DLIBUNWIND_IS_BAREMETAL=ON -DLIBUNWIND_USE_COMPILER_RT=OFF \
    -DLIBUNWIND_ENABLE_ASSERTIONS=OFF -DLIBCXXABI_ENABLE_ASSERTIONS=OFF \
    >"$work/configure.log" 2>&1 || { tail -n 40 "$work/configure.log" >&2; exit 1; }

echo "==> [libcxx] building" >&2
cmake --build "$work/build" >"$work/build.log" 2>&1 || {
    grep -E -A 12 "^FAILED:" "$work/build.log" | grep -E "FAILED:|error:|note:" | head -n 60 >&2
    cp "$work/build.log" "$prefix/build-failed.log"
    echo "==> [libcxx] build failed; the whole log is $prefix/build-failed.log" >&2
    exit 1
}
cmake --install "$work/build" >/dev/null
printf '%s\n' "$llvm_version" >"$prefix/.ps5-libcxx-version"
echo "==> [libcxx] installed libc++ $llvm_version for the PS5 in $prefix" >&2
