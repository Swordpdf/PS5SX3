#!/usr/bin/env bash
# build-shaders.sh: the frame generation's shaders (AMD FidelityFX SDK 2.3.0's FSR3 frame interpolation, optical flow only, MIT;
# sources in 3rdparty/GPUOpen/FidelityFX-FG) from HLSL to SPIR-V, into rpcs3/ps5/video/framegen/fg_shaders.inc (the modules as
# arrays with each pass's descriptor bindings and workgroup size, read back from the SPIR-V by genspvinc.py).
#
# Needs glslang's glslangValidator built with its HLSL front end (ENABLE_HLSL=ON; RPCS3's 3rdparty/glslang builds one), as
# GLSLANG=<path> or on the PATH. DXC is not needed. FFX=<dir> takes the sources from elsewhere.
#
# The passes and their names in ps5_framegen.cpp: the optical flow's luma, its pyramid, the scene change detection's histogram and
# divergence, the search, the filter and the upscale (FSR3's "v5" optical flow); the interpolation's setup, vector field and
# interpolation (fg_fi_*: FSR3's passes cut down to the optical flow path, see the notes in 3rdparty/GPUOpen/FidelityFX-FG).
#
# Copyright (C) 2026 swordpdf
# SPDX-License-Identifier: GPL-2.0-only
set -euo pipefail
root=$(cd "$(dirname "$0")/../../.." && pwd)
ffx=${FFX:-$root/3rdparty/GPUOpen/FidelityFX-FG}
glslang=${GLSLANG:-glslangValidator}
out=$root/rpcs3/ps5/video/framegen/fg_shaders.inc
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

passes=(
	of_prepare_luma:ffx_opticalflow_prepare_luma_pass
	of_luma_pyramid:ffx_opticalflow_compute_luminance_pyramid_pass
	of_scd_histogram:ffx_opticalflow_generate_scd_histogram_pass
	of_scd_divergence:ffx_opticalflow_compute_scd_divergence_pass
	of_search:ffx_opticalflow_compute_optical_flow_advanced_pass_v5
	of_filter:ffx_opticalflow_filter_optical_flow_pass_v5
	of_scale:ffx_opticalflow_scale_optical_flow_advanced_pass_v5
	fi_setup:fg_fi_setup_pass
	fi_vector_field:fg_fi_of_vector_field_pass
	fi_interpolate:fg_fi_interpolation_pass
)

# FFX_FG_OF_ONLY: the optical flow path alone (no game motion vectors or depth). FFX_FG_PORTABLE_WAVE: the search's reductions in
# shared memory instead of wave operations that assume 32 or 64 lanes. FFX_HLSL_SM=60: glslang has no SM 6.2 types.
# Bindings: t# 0+, u# 100+, b# 200+, s# 300+, structured buffers 400+ (one descriptor set).
args=(-D -V -e CS -S comp --target-env vulkan1.1 -I"$ffx/api/internal/gpu" -I"$ffx/framegeneration/fsr3/include/gpu"
	-DFFX_GPU=1 -DFFX_HLSL=1 -DFFX_FG_OF_ONLY=1 -DFFX_FG_PORTABLE_WAVE=1 -DFFX_HLSL_SM=60 -DFFX_HALF=0
	-DFFX_IMPLICIT_SHADER_REGISTER_BINDING_HLSL=0 -DFFX_FRAMEINTERPOLATION_EMBED_ROOTSIG=0 -DFFX_OPTICALFLOW_EMBED_ROOTSIG=0
	-DFFX_FRAMEINTERPOLATION_OPTION_LOW_RES_MOTION_VECTORS=0 -DFFX_FRAMEINTERPOLATION_OPTION_JITTER_MOTION_VECTORS=0
	-DFFX_FRAMEINTERPOLATION_OPTION_INVERTED_DEPTH=0
	--shift-texture-binding 0 --shift-image-binding 100 --shift-uav-binding 100 --shift-ssbo-binding 400
	--shift-cbuffer-binding 200 --shift-sampler-binding 300)

specs=()
for pass in "${passes[@]}"; do
	name=${pass%%:*}
	file=${pass#*:}
	"$glslang" "${args[@]}" "$ffx/framegeneration/fsr3/internal/shaders/$file.hlsl" -o "$tmp/$file.spv" > "$tmp/$file.log" 2>&1 || { cat "$tmp/$file.log"; exit 1; }
	specs+=("$name=$tmp/$file.spv")
done

python3 "$root/tools/ps5/framegen/genspvinc.py" "$out" "${specs[@]}"
