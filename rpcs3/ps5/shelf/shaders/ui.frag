#version 450
#extension GL_GOOGLE_include_directive : require
// RPCS3-PS5 launcher: what the UI draws, by kind (the fourth parameter, p.w):
//   0  a glyph from the signed-distance atlas: p.x = the field's edge, p.y = its softness
//   1  a rounded rectangle with a vertical gradient from c0 (top) to c1 (bottom): p.xy = half size, p.z = corner radius; with q = 1 the
//      gradient goes from c0 at the left to c1 at the right (the XMB's focus bars)
//   2  a picture in a rounded rectangle: c0 multiplies it, c1 is a sheen (rgb, strength in a) that passes over at q (-1 to 2)
//   3  a soft shadow or glow of a rounded rectangle: q = its blur in pixels
//   4  the outline of a rounded rectangle: q = its width in pixels
//   5  an arc: p.x = radius, p.y = width, p.z = the angle it starts at (radians), q = how far it goes
// The shape kinds get their position in pixels from the shape's centre in v_local, so that edges are one pixel wide at any size.
// SPDX-License-Identifier: GPL-2.0-only
#include "common.glsl"

layout(set = 0, binding = 0) uniform sampler2D u_tex;

layout(push_constant) uniform Push
{
	vec4 screen;
	vec4 flags;
} pc;

layout(location = 0) in vec2 v_uv;
layout(location = 1) in vec2 v_local;
layout(location = 2) flat in vec4 v_c0;
layout(location = 3) flat in vec4 v_c1;
layout(location = 4) flat in vec4 v_p;
layout(location = 5) flat in float v_q;

layout(location = 0) out vec4 o_color;

float rrect(vec2 p, vec2 half_size, float r)
{
	const vec2 q = abs(p) - half_size + vec2(r);
	return length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - r;
}

void main()
{
	// Sampled outside the branches on purpose (a sample in divergent control flow is not safe on every compiler).
	const vec4 tex = texture(u_tex, v_uv);
	const int kind = int(v_p.w + 0.5);
	vec4 c;

	if (kind == 0)
	{
		const float a = smoothstep(v_p.x - v_p.y, v_p.x + v_p.y, tex.r);
		c = vec4(v_c0.rgb, v_c0.a * a);
	}
	else if (kind == 1)
	{
		const float d = rrect(v_local, v_p.xy, v_p.z);
		const float t = v_q > 0.5 ? clamp(v_local.x / (2.0 * v_p.x) + 0.5, 0.0, 1.0) : clamp(v_local.y / (2.0 * v_p.y) + 0.5, 0.0, 1.0);
		const vec4 fill = mix(v_c0, v_c1, t);
		c = vec4(fill.rgb, fill.a * clamp(0.5 - d, 0.0, 1.0));
	}
	else if (kind == 2)
	{
		const float d = rrect(v_local, v_p.xy, v_p.z);
		const float a = clamp(0.5 - d, 0.0, 1.0);
		vec3 rgb = tex.rgb * v_c0.rgb;
		const float diag = dot(v_local / v_p.xy, vec2(0.62, -0.34));
		const float sheen = exp(-pow((diag - v_q) * 3.2, 2.0));
		rgb += v_c1.rgb * v_c1.a * sheen;
		rgb += vec3(0.07) * smoothstep(-2.0, 0.0, d);
		c = vec4(rgb, v_c0.a * a * tex.a);
	}
	else if (kind == 3)
	{
		const float d = rrect(v_local, v_p.xy, v_p.z);
		const float s = max(v_q, 0.5);
		float a = 1.0 - smoothstep(-s, s, d);
		a *= a;
		c = vec4(v_c0.rgb, v_c0.a * a);
	}
	else if (kind == 4)
	{
		const float d = rrect(v_local, v_p.xy, v_p.z);
		const float r = abs(d + v_q * 0.5) - v_q * 0.5;
		c = vec4(v_c0.rgb, v_c0.a * clamp(0.5 - r, 0.0, 1.0));
	}
	else
	{
		const float r = length(v_local);
		const float ring = clamp(0.5 - (abs(r - v_p.x) - v_p.y * 0.5), 0.0, 1.0);
		const float tau = 6.28318530718;
		const float da = mod(atan(v_local.y, v_local.x) - v_p.z + tau * 2.0, tau);
		const float aa = 1.0 / max(r, 1.0);
		const float inside = smoothstep(0.0, aa, da) * (1.0 - smoothstep(v_q - aa, v_q, da));
		c = vec4(v_c0.rgb, v_c0.a * ring * inside);
	}

	o_color = vec4(shelf_out(c.rgb, pc.flags.x), c.a);
}
