#version 450
// RPCS3-PS5 launcher: text and shapes, in screen pixels.
// SPDX-License-Identifier: GPL-2.0-only

layout(push_constant) uniform Push
{
	vec4 screen; // width, height, 1/width, 1/height
	vec4 flags;  // x = 1 when the target is sRGB
} pc;

layout(location = 0) in vec2 a_pos;
layout(location = 1) in vec2 a_uv;
layout(location = 2) in vec2 a_local;
layout(location = 3) in vec4 a_c0;
layout(location = 4) in vec4 a_c1;
layout(location = 5) in vec4 a_p;
layout(location = 6) in float a_q;

layout(location = 0) out vec2 v_uv;
layout(location = 1) out vec2 v_local;
layout(location = 2) flat out vec4 v_c0;
layout(location = 3) flat out vec4 v_c1;
layout(location = 4) flat out vec4 v_p;
layout(location = 5) flat out float v_q;

void main()
{
	v_uv = a_uv;
	v_local = a_local;
	v_c0 = a_c0;
	v_c1 = a_c1;
	v_p = a_p;
	v_q = a_q;
	gl_Position = vec4(a_pos * pc.screen.zw * 2.0 - 1.0, 0.0, 1.0);
}
