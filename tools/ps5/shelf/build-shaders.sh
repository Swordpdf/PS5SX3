#!/usr/bin/env bash
# RPCS3-PS5: compiles rpcs3/ps5/shelf/shaders/*.vert|*.frag (the launcher's) to SPIR-V and writes rpcs3/ps5/shelf/shelf_shaders.inc, and
# rpcs3/ps5/video/probe_shaders/*.comp (the GPU probe's) to rpcs3/ps5/video/ps5_probe_shaders.inc.
#
#   tools/ps5/shelf/build-shaders.sh
#
# Uses the glslang that RPCS3 vendors (3rdparty/glslang), as built for the host harness (build-ps5-host/), through the small
# tool glsl2spv.cpp; the tool is compiled into a temporary folder by the host's c++. Run it when a shader changes and commit the .inc.
#
# Copyright (C) 2026 swordpdf
# SPDX-License-Identifier: GPL-2.0-only

set -euo pipefail

root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../../.." && pwd)
build=${PS5_HOST_BUILD:-$root/build-ps5-host}
glslang_src=$root/3rdparty/glslang/glslang
glslang_lib=$build/3rdparty/glslang/glslang/glslang/libglslang.a
spirv_lib=$build/3rdparty/glslang/glslang/SPIRV/libSPIRV.a
shaders=$root/rpcs3/ps5/shelf/shaders
out=$root/rpcs3/ps5/shelf/shelf_shaders.inc

for f in "$glslang_lib" "$spirv_lib"; do
	[[ -f $f ]] || { echo "build-shaders.sh: $f is missing (build the host harness first: tools/ps5/host/build-host.sh)" >&2; exit 2; }
done

tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT

cxx=${CXX:-c++}
"$cxx" -std=c++20 -O1 -o "$tmp/glsl2spv" "$root/tools/ps5/shelf/glsl2spv.cpp" \
	"$glslang_src/glslang/ResourceLimits/ResourceLimits.cpp" \
	-I"$glslang_src" -I"$glslang_src/glslang/Include" -I"$root/build-ps5-host/3rdparty/glslang/glslang" \
	"$spirv_lib" "$glslang_lib" "$spirv_lib" -lpthread

"$tmp/glsl2spv" -o "$out" -I"$shaders" "$shaders"/*.vert "$shaders"/*.frag

probe_shaders=$root/rpcs3/ps5/video/probe_shaders
"$tmp/glsl2spv" -o "$root/rpcs3/ps5/video/ps5_probe_shaders.inc" -p probe_spv_ -I"$probe_shaders" "$probe_shaders"/*.comp
