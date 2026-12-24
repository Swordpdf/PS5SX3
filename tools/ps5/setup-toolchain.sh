#!/usr/bin/env bash
# RPCS3-PS5: makes the toolchain tools/build-ps5.sh uses, in <workspace>/toolchain (or $PS5_TOOLCHAIN_DIR):
#
#   LLVM-22.1.8-Linux-X64/   clang, lld and the LLVM tools from the official release (checked against its SHA-256)
#   ps5-payload-sdk/         ps5-payload-dev v0.42 with Mihawk-99's platform layer, from PS5_PayloadSDK at 9a57ba7
#   ps5-payload-sdk-1442/    the payload ELFs' SDK (2026-12-24): the ps5-payload-dev v0.50 release (checked against its SHA-256) with
#                            crt1.o rebuilt from master dfcd88c, whose kernel table knows firmware up to 14.42 (v0.50: 14.22,
#                            v0.42: 13.60), and tools/ps5/payload-sdk/crt-iommu-on-demand.patch; for the toast relay, the PS5SX3
#                            Helper and the installer only (PS5_PAYLOAD_ELF_SDK)
#   ps5-libcxx-22.1.8/       libc++, libc++abi and libunwind 22.1.8 for the PS5 (tools/ps5/build-libcxx.sh)
#   ps5-ffmpeg-8.1.1/        FFmpeg 8.1.1 for the PS5 (tools/ps5/build-ffmpeg.sh)
#
#   tools/ps5/setup-toolchain.sh [--only llvm|sdk|payload-sdk|libcxx|ffmpeg]
#
# Each step is skipped when its result is there already. Needs git, curl, unzip, patch, tar with xz, cmake, ninja, make, python3
# and a host C/C++ compiler; PS5_PAYLOAD_SDK_FORK names the PS5_PayloadSDK checkout (default <workspace>/
# PS5_PayloadSDK, cloned from GitHub when missing). The SDK revision is PS5_RetroArch's pin, which adds the libc
# functions RPCS3 needs (getcwd, isatty, readlink, ...) over PS5_Vulkan's.
#
# Copyright (C) 2026 swordpdf
# SPDX-License-Identifier: GPL-2.0-only

set -euo pipefail

repo=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
workspace=$(cd -- "$repo/.." && pwd)
toolchain=${PS5_TOOLCHAIN_DIR:-$workspace/toolchain}
only=""

while (( $# )); do
	case $1 in
		--only) only=$2; shift 2 ;;
		*) echo "usage: $0 [--only llvm|sdk|payload-sdk|libcxx|ffmpeg]" >&2; exit 2 ;;
	esac
done

llvm_version=22.1.8
llvm_name=LLVM-$llvm_version-Linux-X64
llvm_url=https://github.com/llvm/llvm-project/releases/download/llvmorg-$llvm_version/$llvm_name.tar.xz
llvm_sha256=df0e1ecf16caf3489a272a5eea4eec9b0d82878f6477fa309504f918a0006384
llvm_size=1938859476

sdk_revision=9a57ba76c8df57291350282282cbad4afee931d2
sdk_fork=${PS5_PAYLOAD_SDK_FORK:-$workspace/PS5_PayloadSDK}
sdk_url=https://github.com/mihawk-99/PS5_PayloadSDK.git

elf_sdk_url=https://github.com/ps5-payload-dev/sdk/releases/download/v0.50/ps5-payload-sdk.zip
elf_sdk_sha256=2993a69e52fea04a32bf1753318fc60b3f918ab635bdf946870e7d1849557bb2
elf_sdk_size=8839112
elf_sdk_crt=dfcd88c5b30c6afd60a8ee771e46fef23e6a6aa0 # "Added 14.42 Support", 2026-12-23; everything after v0.50 is in crt/
elf_sdk_repo=https://github.com/ps5-payload-dev/sdk.git
# crt-iommu-on-demand.patch (as PS5SX2's payload SDK): since v0.43 the start-up code searches kernel memory for the IOMMU's softc at every
# start, on every firmware, and quits when it finds none; only the kernel_iommu_* calls (and kernel_set_qaflags-type writes from 7.00)
# need it, which no PS5SX3 payload makes, so the search runs on first use.
elf_sdk_patch=$repo/tools/ps5/payload-sdk/crt-iommu-on-demand.patch
elf_sdk_stamp="v0.50 + crt1.o from $elf_sdk_crt + crt-iommu-on-demand.patch $(tr -d '\r' < "$elf_sdk_patch" | sha256sum | cut -c1-16)"

mkdir -p "$toolchain" "$toolchain/cache"

want() {
	[[ -z $only || $only == "$1" ]]
}

# Downloads a large file through connections that may be cut: resumes until the size matches.
download() {
	local url=$1 out=$2 size=$3 attempt
	for attempt in $(seq 1 200); do
		[[ $(stat -c %s "$out" 2>/dev/null || echo 0) -ge $size ]] && break
		curl -sSL --retry 2 -C - -o "$out" "$url" || echo "download interrupted at $(stat -c %s "$out" 2>/dev/null || echo 0) bytes (attempt $attempt)" >&2
	done
	[[ $(stat -c %s "$out") -eq $size ]] || { echo "download of $url incomplete" >&2; exit 1; }
}

if want llvm && [[ ! -x $toolchain/$llvm_name/bin/clang ]]; then
	echo "==> [toolchain] LLVM $llvm_version" >&2
	archive=$toolchain/cache/$llvm_name.tar.xz
	download "$llvm_url" "$archive" "$llvm_size"
	printf '%s  %s\n' "$llvm_sha256" "$archive" | sha256sum --check --strict >/dev/null
	d=$llvm_name
	tar -xJf "$archive" -C "$toolchain" --wildcards \
		"$d/bin/clang" "$d/bin/clang++" "$d/bin/clang-2*" "$d/bin/clang-cpp" \
		"$d/bin/lld" "$d/bin/ld.lld" "$d/bin/llvm-ar" "$d/bin/llvm-ranlib" "$d/bin/llvm-nm" \
		"$d/bin/llvm-objcopy" "$d/bin/llvm-strip" "$d/bin/llvm-readelf" "$d/bin/llvm-readobj" \
		"$d/bin/llvm-objdump" "$d/bin/llvm-symbolizer" "$d/bin/llvm-addr2line" "$d/bin/llvm-tblgen" \
		"$d/bin/clang-tblgen" "$d/bin/llvm-config" "$d/bin/llvm-dwarfdump" \
		"$d/lib/clang/*" "$d/lib/libLLVM*" "$d/lib/libclang-cpp*" "$d/lib/x86_64-unknown-linux-gnu/*"
	rm -f -- "$archive"
fi

export PS5_LLVM_DIR=$toolchain/$llvm_name
export PS5_PAYLOAD_SDK=$toolchain/ps5-payload-sdk

if want sdk && [[ ! -f $PS5_PAYLOAD_SDK/.ps5-sdk-revision || $(<"$PS5_PAYLOAD_SDK/.ps5-sdk-revision") != "$sdk_revision" ]]; then
	echo "==> [toolchain] payload SDK at ${sdk_revision:0:7}" >&2
	if [[ ! -d $sdk_fork/.git ]]; then
		git clone -q "$sdk_url" "$sdk_fork"
	fi
	git -C "$sdk_fork" cat-file -e "$sdk_revision^{commit}" 2>/dev/null || git -C "$sdk_fork" fetch -q origin
	tree=$(mktemp -d)
	git -C "$sdk_fork" archive "$sdk_revision" | tar -x -C "$tree"
	bash "$tree/platform/tools/setup-sdk.sh" "$PS5_PAYLOAD_SDK" "$sdk_revision" "$toolchain/cache" >&2
	rm -rf -- "$tree"
fi

elf_sdk=$toolchain/ps5-payload-sdk-1442
if want payload-sdk && [[ ! -f $elf_sdk/.ps5sx3-sdk-revision || $(<"$elf_sdk/.ps5sx3-sdk-revision") != "$elf_sdk_stamp" ]]; then
	echo "==> [toolchain] payload-ELF SDK: v0.50 with crt1.o at ${elf_sdk_crt:0:7}" >&2
	archive=$toolchain/cache/ps5-payload-sdk-v0.50.zip
	download "$elf_sdk_url" "$archive" "$elf_sdk_size"
	printf '%s  %s\n' "$elf_sdk_sha256" "$archive" | sha256sum --check --strict >/dev/null
	tree=$(mktemp -d)
	unzip -q "$archive" -d "$tree/rel"
	git init -q "$tree/src"
	git -C "$tree/src" fetch -q --depth 1 "$elf_sdk_repo" "$elf_sdk_crt"
	git -C "$tree/src" checkout -q FETCH_HEAD
	tr -d '\r' < "$elf_sdk_patch" | patch -s -p1 -d "$tree/src"
	# the crt with an LLVM that has ld.lld (the SDK's Makefile would take the newest llvm-config-NN on the PATH)
	make -C "$tree/src/crt" LLVM_CONFIG="${LLVM_CONFIG:-$PS5_LLVM_DIR/bin/llvm-config}" crt1.o >&2
	rm -rf -- "$elf_sdk"
	mv "$tree/rel/ps5-payload-sdk" "$elf_sdk"
	cp "$tree/src/crt/crt1.o" "$elf_sdk/target/lib/crt1.o"
	printf '%s\n' "$elf_sdk_stamp" > "$elf_sdk/.ps5sx3-sdk-revision"
	rm -rf -- "$tree"
fi

if want libcxx && [[ ! -f $toolchain/ps5-libcxx-22.1.8/lib/libc++.a ]]; then
	echo "==> [toolchain] libc++ $llvm_version for the PS5" >&2
	bash "$repo/tools/ps5/build-libcxx.sh" "$toolchain/ps5-libcxx-22.1.8"
fi

if want ffmpeg && [[ ! -f $toolchain/ps5-ffmpeg-8.1.1/lib/libavcodec.a ]]; then
	echo "==> [toolchain] FFmpeg 8.1.1 for the PS5" >&2
	bash "$repo/tools/ps5/build-ffmpeg.sh" "$toolchain/ps5-ffmpeg-8.1.1"
fi

echo "==> [toolchain] ready in $toolchain" >&2
