// PS5SX3's port (AI-assisted, 2026-11-15): NVIDIA Image Scaling SDK v1.0.3, NIS/NIS_Main.glsl from
// https://github.com/NVIDIAGameWorks/NVIDIAImageScaling (commit 35e13ba3), adapted for RPCS3's Vulkan compute tasks
// and kept as a C++ raw string (nothing is read from disk at runtime). Changes from the upstream file:
// - the configuration block is a push constant block (%push_block%), same members and order as NISConfig (112 bytes);
// - combined image samplers instead of separate texture2D + sampler objects (RPCS3's program inputs), and a
//   format qualifier (rgba8) on the output image so that no shaderStorageImageWriteWithoutFormat is needed;
// - the 16-bit extensions are not enabled (NIS_USE_HALF_PRECISION is 0, everything runs in fp32);
// - NIS_UNROLL is [[unroll]] (GL_EXT_control_flow_attributes) so the 6x6 filter arrays stay in registers;
// - block size, thread group size and the other NIS defines come from nis_pass.cpp (%NIS_DEFINITIONS%) and
//   NIS_Scaler.h is pasted in at %NIS_SCALER_IMPORT%.

R"--NIS--(
#version 450

// The MIT License(MIT)
//
// Copyright(c) 2022 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
//
// Permission is hereby granted, free of charge, to any person obtaining a copy of
// this software and associated documentation files(the "Software"), to deal in
// the Software without restriction, including without limitation the rights to
// use, copy, modify, merge, publish, distribute, sublicense, and / or sell copies of
// the Software, and to permit persons to whom the Software is furnished to do so,
// subject to the following conditions :
//
// The above copyright notice and this permission notice shall be included in all
// copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS
// FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.IN NO EVENT SHALL THE AUTHORS OR
// COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER
// IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
// CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.

//---------------------------------------------------------------------------------
// NVIDIA Image Scaling SDK  - v1.0.3
//---------------------------------------------------------------------------------
// GLSL main example
//---------------------------------------------------------------------------------
// PS5SX3's port (AI-assisted, 2026-11-15) for RPCS3-PS5's Vulkan output scaling.
//---------------------------------------------------------------------------------

#extension GL_EXT_control_flow_attributes : require

#define NIS_GLSL 1

%NIS_DEFINITIONS%

#ifndef NIS_SCALER
#define NIS_SCALER 1
#endif

layout(%push_block%) uniform const_buffer
{
    float kDetectRatio;
    float kDetectThres;
    float kMinContrastRatio;
    float kRatioNorm;

    float kContrastBoost;
    float kEps;
    float kSharpStartY;
    float kSharpScaleY;

    float kSharpStrengthMin;
    float kSharpStrengthScale;
    float kSharpLimitMin;
    float kSharpLimitScale;

    float kScaleX;
    float kScaleY;

    float kDstNormX;
    float kDstNormY;
    float kSrcNormX;
    float kSrcNormY;

    uint kInputViewportOriginX;
    uint kInputViewportOriginY;
    uint kInputViewportWidth;
    uint kInputViewportHeight;

    uint kOutputViewportOriginX;
    uint kOutputViewportOriginY;
    uint kOutputViewportWidth;
    uint kOutputViewportHeight;

    float reserved0;
    float reserved1;
};

layout(set=0,binding=0) uniform sampler2D in_texture;
layout(set=0,binding=1,rgba8) uniform writeonly image2D out_texture;

#if NIS_SCALER
layout(set=0,binding=2) uniform sampler2D coef_scaler;
layout(set=0,binding=3) uniform sampler2D coef_usm;
#endif

%NIS_SCALER_IMPORT%

layout(local_size_x=NIS_THREAD_GROUP_SIZE) in;
void main()
{
    #if NIS_SCALER
        NVScaler(gl_WorkGroupID.xy, gl_LocalInvocationID.x);
    #else
        NVSharpen(gl_WorkGroupID.xy, gl_LocalInvocationID.x);
    #endif
}
)--NIS--"
