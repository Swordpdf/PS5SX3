#!/usr/bin/env bash
# RPCS3-PS5: builds the PS5 title.
#
#   tools/build-ps5.sh [--jobs N] [--reconfigure] [--release|--debug] [--llvm] [--vulkan] [--fsr4] [--target NAME]
#
# Output:
#   build-ps5/rpcs3_ps5.elf                     the linked title ELF, with symbols (and rpcs3_ps5.elf.map)
#   build-ps5/title/PPSA99303/                  the title folder: eboot.bin, sce_module/libc.prx, sce_sys/
#   build-ps5/title/PPSA99303.sha256            its digests
# --llvm builds with the LLVM PPU/SPU recompilers (RPCS3_PS5_LLVM) into build-ps5-llvm/ instead.
# --vulkan builds the Vulkan renderer (RPCS3_PS5_VULKAN), into build-ps5-vk/ (build-ps5-llvm-vk/ with --llvm). Linking
# the title then needs RADV-PS5's archive (PS5_RADV_ARCHIVE); compiling does not (--target rpcs3_emu).
# --target builds one target (default: rpcs3_ps5, the title).
# tools/deploy-ps5.sh puts the folder on a console.
#
# Environment (defaults: the workspace layout <workspace>/{rpcs3,PS5_Vulkan,toolchain}):
#   PS5_PAYLOAD_SDK   payload SDK with Mihawk-99's platform layer   <workspace>/toolchain/ps5-payload-sdk
#   PS5_PAYLOAD_ELF_SDK  the payload ELFs' SDK (firmware to 14.42)  <workspace>/toolchain/ps5-payload-sdk-1442 (relay, helper)
#   PS5_LLVM_DIR      clang/lld 22.1.8                              <workspace>/toolchain/LLVM-22.1.8-Linux-X64
#   PS5_LIBCXX_DIR    libc++ 22.1.8 for the PS5 (build-libcxx.sh)   <workspace>/toolchain/ps5-libcxx-22.1.8
#   PS5_FFMPEG_DIR    FFmpeg 8.1.1 for the PS5 (build-ffmpeg.sh)    <workspace>/toolchain/ps5-ffmpeg-8.1.1
#   PS5_VULKAN_DIR    Mihawk-99's PS5_Vulkan checkout               <workspace>/PS5_Vulkan
#   PS5_LLVM_PREFIX   LLVM 22.1.8 for the PS5 (build-llvm.sh)       <workspace>/toolchain/ps5-llvm-22.1.8 (--llvm)
#   PS5_VULKAN_HEADERS_DIR  Khronos Vulkan-Headers v1.4.341         <workspace>/toolchain/vulkan-headers-1.4.341 (--vulkan)
#   PS5_RADV_ARCHIVE  RADV-PS5 (PS5_Vulkan tools/build-radv.sh)     $PS5_VULKAN_DIR/.deps/native/radv-release/lib/libvulkan_radeon.ps5.a (--vulkan)
#   PS5_FSR4_SDK      staged ps5-fsr4 SDK                           <workspace>/toolchain/ps5-fsr4-0.1.0 (--fsr4)
# See PORTING_NOTES.md ("Toolchain") for how each is made.
#
# Copyright (C) 2026 swordpdf, Bushigan
# SPDX-License-Identifier: GPL-2.0-only

set -euo pipefail

root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
workspace=$(cd -- "$root/.." && pwd)
toolchain=${PS5_TOOLCHAIN_DIR:-$workspace/toolchain}

jobs=$(nproc 2>/dev/null || echo 2)
reconfigure=0
build_type=Release
llvm=0
vulkan=0
fsr4=0
target=rpcs3_ps5

while (( $# )); do
	case $1 in
		--jobs | -j) jobs=$2; shift 2 ;;
		--reconfigure) reconfigure=1; shift ;;
		--release) build_type=Release; shift ;;
		--debug) build_type=RelWithDebInfo; shift ;;
		--llvm) llvm=1; shift ;;
		--vulkan) vulkan=1; shift ;;
		--fsr4) fsr4=1; vulkan=1; shift ;;
		--target) target=$2; shift 2 ;;
		-h | --help) sed -n '2,29p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; exit 0 ;;
		*) echo "build-ps5.sh: unknown option $1" >&2; exit 2 ;;
	esac
done

export PS5_PAYLOAD_SDK=${PS5_PAYLOAD_SDK:-$toolchain/ps5-payload-sdk}
export PS5_PAYLOAD_ELF_SDK=${PS5_PAYLOAD_ELF_SDK:-$toolchain/ps5-payload-sdk-1442}
export PS5_LLVM_DIR=${PS5_LLVM_DIR:-$toolchain/LLVM-22.1.8-Linux-X64}
export PS5_LIBCXX_DIR=${PS5_LIBCXX_DIR:-$toolchain/ps5-libcxx-22.1.8}
export PS5_FFMPEG_DIR=${PS5_FFMPEG_DIR:-$toolchain/ps5-ffmpeg-8.1.1}
export PS5_VULKAN_DIR=${PS5_VULKAN_DIR:-$workspace/PS5_Vulkan}
export PS5_LLVM_PREFIX=${PS5_LLVM_PREFIX:-$toolchain/ps5-llvm-22.1.8}
export PS5_VULKAN_HEADERS_DIR=${PS5_VULKAN_HEADERS_DIR:-$toolchain/vulkan-headers-1.4.341}
export PS5_RADV_ARCHIVE=${PS5_RADV_ARCHIVE:-$PS5_VULKAN_DIR/.deps/native/radv-release/lib/libvulkan_radeon.ps5.a}
export PS5_FSR4_SDK=${PS5_FSR4_SDK:-$toolchain/ps5-fsr4-0.1.0}

missing=0
check() {
	[[ -e $2 ]] || { echo "build-ps5.sh: $1: $2 is missing" >&2; missing=1; }
}
check PS5_PAYLOAD_SDK "$PS5_PAYLOAD_SDK/target/lib/libkernel.so" # the title links only the SDK's import stubs (tools/ps5/link-title.sh)
check PS5_PAYLOAD_ELF_SDK "$PS5_PAYLOAD_ELF_SDK/target/lib/crt1.o" # the toast relay's and the helper's start-up code (setup-toolchain.sh --only payload-sdk)
check PS5_LLVM_DIR "$PS5_LLVM_DIR/bin/clang++"
check PS5_LIBCXX_DIR "$PS5_LIBCXX_DIR/lib/libc++.a"
check PS5_FFMPEG_DIR "$PS5_FFMPEG_DIR/lib/libavcodec.a"
check PS5_VULKAN_DIR "$PS5_VULKAN_DIR/tools/radv-link.sh"
(( ! llvm )) || check PS5_LLVM_PREFIX "$PS5_LLVM_PREFIX/lib/cmake/llvm/LLVMConfig.cmake"
(( ! vulkan )) || check PS5_VULKAN_HEADERS_DIR "$PS5_VULKAN_HEADERS_DIR/include/vulkan/vulkan.h"
(( ! fsr4 )) || check PS5_FSR4_SDK "$PS5_FSR4_SDK/lib/libps5_fsr4.a"
for tool in cmake ninja python3; do
	command -v "$tool" >/dev/null || { echo "build-ps5.sh: $tool is not installed" >&2; missing=1; }
done
(( missing == 0 )) || exit 2

build="$root/build-ps5"
extra=()
if (( llvm )); then
	build="$root/build-ps5-llvm"
	extra=(-DRPCS3_PS5_LLVM=ON -DPS5_LLVM_PREFIX="$PS5_LLVM_PREFIX")
fi
if (( vulkan )); then
	build="$build-vk"
	extra+=(-DRPCS3_PS5_VULKAN=ON -DPS5_VULKAN_HEADERS_DIR="$PS5_VULKAN_HEADERS_DIR" -DPS5_RADV_ARCHIVE="$PS5_RADV_ARCHIVE")
fi
# An FSR4 build has a folder of its own (build-ps5[-llvm]-vk-fsr4), so that a plain build never links the GPL-3.0-or-later SDK
# because an earlier configure left PS5_FSR4_SDK in the cache; the plain folders are configured with it empty.
if (( fsr4 )); then
	build="$build-fsr4"
	extra+=(-DPS5_FSR4_SDK="$PS5_FSR4_SDK")
else
	extra+=(-DPS5_FSR4_SDK=)
fi

if (( reconfigure )) || [[ ! -f $build/build.ninja ]]; then
	cmake -G Ninja -S "$root" -B "$build" \
		-DCMAKE_TOOLCHAIN_FILE="$root/buildfiles/ps5/PS5Toolchain.cmake" \
		-DCMAKE_BUILD_TYPE="$build_type" \
		-DPS5_VULKAN_DIR="$PS5_VULKAN_DIR" \
		-DPS5_FFMPEG_DIR="$PS5_FFMPEG_DIR" \
		"${extra[@]+"${extra[@]}"}"
fi

ninja -C "$build" -j "$jobs" "$target"

if [[ $target == rpcs3_ps5 ]]; then
	echo
	echo "build-ps5.sh: $build/rpcs3_ps5.elf"
	for folder in "$build"/title/PPSA*/; do
		[[ -d $folder ]] && echo "build-ps5.sh: title folder ${folder%/}"
	done
fi
