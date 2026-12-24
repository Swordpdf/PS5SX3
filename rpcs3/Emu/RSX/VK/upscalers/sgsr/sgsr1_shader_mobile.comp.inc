// PS5SX3's port (AI-assisted, 2026-11-15): Snapdragon(TM) Game Super Resolution 1, sgsr/v1/include/glsl/sgsr1_shader_mobile.frag
// from https://github.com/SnapdragonStudios/snapdragon-gsr (commit d926f074), turned into a compute shader for RPCS3's Vulkan
// output scaling and kept as a C++ raw string (nothing is read from disk at runtime). The algorithm (the body of the upstream
// main(), here SgsrFilter()) is unchanged; the changes are:
// - a compute entry point: one invocation per output pixel, the texture coordinate of the pixel centre computed from the
//   push constants instead of interpolated from a vertex shader, the result written with imageStore (rgba8 like RPCS3's FSR 1);
// - ViewportInfo, EdgeSharpness and EdgeThreshold come from a push constant block (%push_block%) filled by sgsr_pass.cpp;
// - `mode` is a const int (textureGather needs a constant component in Vulkan GLSL) and the precision qualifiers of the
//   OpenGL ES original are dropped (desktop GLSL 4.50, everything in fp32).
//
// The upstream repository's LICENSE file:
//
// Copyright (c) 2023, Qualcomm Innovation Center, Inc. All rights reserved.
//
// Redistribution and use in source and binary forms, with or without
// modification, are permitted provided that the following conditions are met:
//
// 1. Redistributions of source code must retain the above copyright notice,
//    this list of conditions and the following disclaimer.
//
// 2. Redistributions in binary form must reproduce the above copyright notice,
//    this list of conditions and the following disclaimer in the documentation
//    and/or other materials provided with the distribution.
//
// 3. Neither the name of the copyright holder nor the names of its contributors
//    may be used to endorse or promote products derived from this software
//    without specific prior written permission.
//
// THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
// AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
// IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
// ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE
// LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
// CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
// SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
// INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
// CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
// ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
// POSSIBILITY OF SUCH DAMAGE.
//
// SPDX-License-Identifier: BSD-3-Clause

R"--SGSR--(
#version 450

//============================================================================================================
//
//
//                  Copyright (c) 2025, Qualcomm Innovation Center, Inc. All rights reserved.
//                              SPDX-License-Identifier: BSD-3-Clause
//
//============================================================================================================

// PS5SX3's port (AI-assisted, 2026-11-15): sgsr1_shader_mobile.frag as a compute shader for RPCS3-PS5's Vulkan output scaling.

////////////////////////
// USER CONFIGURATION //
////////////////////////

/*
* Operation modes:
* RGBA -> 1
* RGBY -> 3
* LERP -> 4
*/
#define OperationMode 1

// PS5SX3: from the push constants (upstream defaults: EdgeThreshold 8.0/255.0, EdgeSharpness 2.0)
#define EdgeThreshold SgsrParams.y

#define EdgeSharpness SgsrParams.x

////////////////////////
////////////////////////
////////////////////////

layout(%push_block%) uniform const_buffer
{
	vec4 ViewportInfo[1];  // xy = 1 / input texture size, zw = input texture size in texels
	vec4 OutputInfo;       // xy = output pixel to input texture coordinate scale, zw = output size in pixels
	vec4 SgsrParams;       // x = EdgeSharpness, y = EdgeThreshold, zw unused
};

layout(set=0, binding=0) uniform sampler2D ps0;
layout(set=0, binding=1, rgba8) uniform writeonly image2D OutputTexture;

float fastLanczos2(float x)
{
	float wA = x-4.0;
	float wB = x*wA-wA;
	wA *= wA;
	return wB*wA;
}
vec2 weightY(float dx, float dy,float c, float std)
{
	float x = ((dx*dx)+(dy* dy))* 0.55 + clamp(abs(c)*std, 0.0, 1.0);
	float w = fastLanczos2(x);
	return vec2(w, w * c);
}

vec4 SgsrFilter(vec2 in_TEXCOORD0)
{
	const int mode = OperationMode;
	float edgeThreshold = EdgeThreshold;
	float edgeSharpness = EdgeSharpness;

	vec4 color;
	if(mode == 1)
		color.xyz = textureLod(ps0,in_TEXCOORD0.xy,0.0).xyz;
	else
		color.xyzw = textureLod(ps0,in_TEXCOORD0.xy,0.0).xyzw;

	float xCenter;
	xCenter = abs(in_TEXCOORD0.x+-0.5);
	float yCenter;
	yCenter = abs(in_TEXCOORD0.y+-0.5);

	//todo: config the SR region based on needs
	//if ( mode!=4 && xCenter*xCenter+yCenter*yCenter<=0.4 * 0.4)
	if ( mode!=4)
	{
		vec2 imgCoord = ((in_TEXCOORD0.xy*ViewportInfo[0].zw)+vec2(-0.5,0.5));
		vec2 imgCoordPixel = floor(imgCoord);
		vec2 coord = (imgCoordPixel*ViewportInfo[0].xy);
		vec2 pl = (imgCoord+(-imgCoordPixel));
		vec4  left = textureGather(ps0,coord, mode);

		float edgeVote = abs(left.z - left.y) + abs(color[mode] - left.y)  + abs(color[mode] - left.z) ;
		if(edgeVote > edgeThreshold)
		{
			coord.x += ViewportInfo[0].x;

			vec4 right = textureGather(ps0,coord + vec2(ViewportInfo[0].x, 0.0), mode);
			vec4 upDown;
			upDown.xy = textureGather(ps0,coord + vec2(0.0, -ViewportInfo[0].y),mode).wz;
			upDown.zw  = textureGather(ps0,coord+ vec2(0.0, ViewportInfo[0].y), mode).yx;

			float mean = (left.y+left.z+right.x+right.w)*0.25;
			left = left - vec4(mean);
			right = right - vec4(mean);
			upDown = upDown - vec4(mean);
			color.w =color[mode] - mean;

			float sum = (((((abs(left.x)+abs(left.y))+abs(left.z))+abs(left.w))+(((abs(right.x)+abs(right.y))+abs(right.z))+abs(right.w)))+(((abs(upDown.x)+abs(upDown.y))+abs(upDown.z))+abs(upDown.w)));
			float std = 2.181818/sum;

			vec2 aWY = weightY(pl.x, pl.y+1.0, upDown.x,std);
			aWY += weightY(pl.x-1.0, pl.y+1.0, upDown.y,std);
			aWY += weightY(pl.x-1.0, pl.y-2.0, upDown.z,std);
			aWY += weightY(pl.x, pl.y-2.0, upDown.w,std);
			aWY += weightY(pl.x+1.0, pl.y-1.0, left.x,std);
			aWY += weightY(pl.x, pl.y-1.0, left.y,std);
			aWY += weightY(pl.x, pl.y, left.z,std);
			aWY += weightY(pl.x+1.0, pl.y, left.w,std);
			aWY += weightY(pl.x-1.0, pl.y-1.0, right.x,std);
			aWY += weightY(pl.x-2.0, pl.y-1.0, right.y,std);
			aWY += weightY(pl.x-2.0, pl.y, right.z,std);
			aWY += weightY(pl.x-1.0, pl.y, right.w,std);

			float finalY = aWY.y/aWY.x;

			float maxY = max(max(left.y,left.z),max(right.x,right.w));
			float minY = min(min(left.y,left.z),min(right.x,right.w));
			finalY = clamp(edgeSharpness*finalY, minY, maxY);

			float deltaY = finalY -color.w;

			//smooth high contrast input
			deltaY = clamp(deltaY, -23.0 / 255.0, 23.0 / 255.0);

			color.x = clamp((color.x+deltaY),0.0,1.0);
			color.y = clamp((color.y+deltaY),0.0,1.0);
			color.z = clamp((color.z+deltaY),0.0,1.0);
		}
	}

	color.w = 1.0;  //assume alpha channel is not used
	return color;
}

// PS5SX3: compute entry point (the upstream fragment shader's in_TEXCOORD0 is the pixel centre's texture coordinate)
layout(local_size_x = 8, local_size_y = 8) in;
void main()
{
	const uvec2 pos = gl_GlobalInvocationID.xy;
	if (pos.x >= uint(OutputInfo.z) || pos.y >= uint(OutputInfo.w))
	{
		return;
	}

	const vec2 in_TEXCOORD0 = (vec2(pos) + vec2(0.5)) * OutputInfo.xy;
	imageStore(OutputTexture, ivec2(pos), SgsrFilter(in_TEXCOORD0));
}
)--SGSR--"
