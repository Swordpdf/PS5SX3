#version 450
#extension GL_GOOGLE_include_directive : require
// RPCS3-PS5 launcher: the background. Two pieces of art (the game being left and the one being chosen) each as a sharp and
// a blurred picture, crossfaded and blurred as a whole by one amount, graded, and darkened towards a deep blue at the left,
// the top and the bottom so that the text on them reads; a soft glow in the accent colour of the selection; a vignette.
// SPDX-License-Identifier: GPL-2.0-only
#include "common.glsl"

layout(set = 0, binding = 0) uniform sampler2D u_a_sharp;
layout(set = 0, binding = 1) uniform sampler2D u_a_blur;
layout(set = 0, binding = 2) uniform sampler2D u_b_sharp;
layout(set = 0, binding = 3) uniform sampler2D u_b_blur;

layout(push_constant) uniform Push
{
	vec4 screen; // width, height, 1/width, 1/height
	vec4 a_xf;   // art A: texture coordinate = screen uv * xy + zw (the cover fit, the zoom and the drift)
	vec4 b_xf;   // art B
	vec4 mixp;   // x = weight of B (the crossfade), y = blur (0 sharp to 1 blurred), z = exposure, w = saturation
	vec4 accent; // rgb = the accent colour, w = the glow's strength
	vec4 scrim;  // x = left, y = bottom, z = top, w = vignette
	vec4 misc;   // x = 1 when the target is sRGB, y = dim (towards the deep colour), z = time in seconds, w = glow height (0..1 of the screen)
	vec4 theme;  // the XMB (2026-10-17): rgb = the theme's colour at the middle, w = 1 for the XMB's background (then accent is the wave's
	             // colour and strength, scrim.x how much of the game's picture shows, misc.z the wave's clock)
} pc;

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 o_color;

vec3 art(sampler2D sharp, sampler2D blurred, vec4 xf, vec2 uv, float blur_amount)
{
	const vec2 t = uv * xf.xy + xf.zw;
	// Both are sampled always (branches around a sample are what some compilers get wrong).
	const vec3 s = texture(sharp, t).rgb;
	const vec3 b = texture(blurred, t).rgb;
	return mix(s, b, blur_amount);
}

// The XMB's wave: one thin line `width` dp wide across the screen at y_dp(x), its distance taken across the line (not straight
// down), with a soft glow around it.
float xmb_line(float y_dp, float curve, float slope, float width)
{
	const float d = abs(y_dp - curve) * inversesqrt(1.0 + slope * slope);
	const float core = 1.0 - smoothstep(width * 0.5 - 0.6, width * 0.5 + 0.9, d);
	const float glow = exp(-d * d / 50.0);
	return core + 0.10 * glow;
}

// TB19.8 (the owner: "closer to the PS3, and sparkles like the PS3"): the wave as the PS3's, two ribbons of fine lines that twist, and
// sparkles along them. All in dp of a 1080-line screen. The functions below also run as GLSL ES 3.00 (a browser preview of the wave),
// so they have no const locals whose values are computed at run time.

// A ribbon's two edges at x and time t: their heights and slopes. They move at their own speeds, so they cross and part again: the
// ribbon twists. r picks the ribbon (0: the main one, 1: the fainter one behind it).
void wave_edges(float x, float t, float r, out float ya, out float yb, out float sa, out float sb)
{
	float k = 6.2831853 / 1920.0;
	float w = 6.2831853 * (1.0 + 0.17 * r);
	float bob = -14.0 * cos(6.2831853 * t / 18.0);
	float pa1 = k * x + w * t / 27.0 + 2.2 * r;
	float pa2 = 2.3 * k * x - w * t / 19.0 + 1.3 + 1.7 * r;
	float pb1 = k * x + w * t / 34.0 + 2.4 - 1.1 * r;
	float pb2 = 1.7 * k * x + w * t / 23.0 + 0.4 + 0.8 * r;
	ya = 522.0 + 40.0 * r + bob - 72.0 * sin(pa1) - 22.0 * sin(pa2);
	yb = 612.0 + 26.0 * r + bob - 50.0 * sin(pb1) - 18.0 * sin(pb2);
	sa = -72.0 * k * cos(pa1) - 50.6 * k * cos(pa2);
	sb = -50.0 * k * cos(pb1) - 30.6 * k * cos(pb2);
}

// A ribbon as the PS3's: n fine lines spread between the two edges (brighter where it narrows and they bunch), its two edge lines
// brighter, a sheet between them that shines towards the edges, and a soft light around it.
float wave_ribbon(float x, float y, float t, float r, int n)
{
	float ya, yb, sa, sb;
	wave_edges(x, t, r, ya, yb, sa, sb);
	float lo = min(ya, yb), hi = max(ya, yb);
	float v = 0.0;
	if (y > lo - 80.0 && y < hi + 80.0)
	{
		float k = 6.2831853 / 1920.0;
		float last = float(n - 1);
		// Folds: where the ribbon opens wide, its lines bunch into two creases that travel along it (the wider, the deeper; the lines
		// never cross: the fold moves each by less than its share).
		float fold = 0.88 * smoothstep(30.0, 130.0, hi - lo);
		float fph = 2.1 * k * x - 6.2831853 * t / 14.0 + 3.0 * r;
		for (int i = 0; i < 24; i++)
		{
			if (i >= n)
				break;
			float s0 = float(i) / last;
			float fa = 12.566371 * s0 + fph;
			float s = s0 + fold * sin(fa) / 12.566371;
			float ds = fold * cos(fa) / 12.566371 * 2.1 * k;
			float pw = 3.1 * k * x + 6.2831853 * t / 11.0 + 6.2831853 * s0 + 1.9 * r;
			float yi = mix(ya, yb, s) + 4.0 * sin(pw);
			float si = mix(sa, sb, s) + (yb - ya) * ds + 12.4 * k * cos(pw);
			float edge = (i == 0 || i == n - 1) ? 1.0 : 0.0;
			v += xmb_line(y, yi, si, mix(1.0, 1.7, edge)) * mix(0.09, 0.5, edge);
		}
		float s = clamp((y - ya) / (yb - ya + 0.001), 0.0, 1.0);
		float inside = smoothstep(lo - 1.0, lo + 2.0, y) * (1.0 - smoothstep(hi - 2.0, hi + 1.0, y));
		float sheen = abs(2.0 * s - 1.0);
		v += inside * (0.05 + 0.10 * sheen * sheen * sheen);
	}
	float mid = 0.5 * (ya + yb) - y;
	return v + 0.09 * exp(-mid * mid / 7200.0);
}

uint wave_hash(uint x)
{
	x ^= x >> 16;
	x *= 0x7feb352du;
	x ^= x >> 15;
	x *= 0x846ca68bu;
	x ^= x >> 16;
	return x;
}

vec4 wave_rand4(float cell, float seed)
{
	uint h = wave_hash(uint(int(cell) + 1048576) * 2654435761u + uint(seed) * 97u);
	uint g = wave_hash(h);
	return vec4(float(h & 0xffffu), float(h >> 16), float(g & 0xffffu), float(g >> 16)) / 65535.0;
}

// Sparkles: points that drift along the main ribbon at a layer's speed (a cell of the moving layer holds one, or none), mostly close to
// it, each fading in and out on its own clock; some flash into a small four-pointed star at their brightest.
float wave_sparkles(float x, float y, float t, float speed, float cell, float seed)
{
	float u = x - t * speed;
	float c0 = floor(u / cell);
	float acc = 0.0;
	for (int dc = -1; dc <= 1; dc++)
	{
		float c = c0 + float(dc);
		vec4 h = wave_rand4(c, seed);
		if (h.w > 0.9)
			continue;
		float px = (c + h.x) * cell + t * speed;
		float ya, yb, sa, sb;
		wave_edges(px, t, 0.0, ya, yb, sa, sb);
		float spread = 14.0 + 80.0 * h.y * h.y;
		float py = 0.5 * (ya + yb) + (h.z * 2.0 - 1.0) * spread + 6.0 * sin(t * 0.7 + 6.2831853 * h.w);
		float period = 3.5 + 3.0 * h.y;
		float life = sin(3.14159265 * fract(t / period + h.x * 7.0));
		life = life * life * life;
		vec2 d = vec2(x - px, y - py);
		float r2 = dot(d, d);
		float size = 0.55 + 0.6 * h.z * h.z;
		float core = exp(-r2 / (size * size));
		float halo = 0.22 * exp(-r2 / (size * size * 9.0));
		float flash = pow(life, 8.0) * step(0.6, h.y);
		float star = flash * 0.4 * (exp(-abs(d.y) * 2.0 - d.x * d.x / (size * size * 22.0)) + exp(-abs(d.x) * 2.0 - d.y * d.y / (size * size * 22.0)));
		acc += life * (core + halo) + star;
	}
	return acc;
}

// The XMB's background (2026-10-17, AI-assisted): the theme's colour, brightest a little above the middle and darker to the edges (an
// ellipse through the corners, as the design's radial gradient), the game's picture over it as much as scrim.x says, and the wave (TB19.8:
// the PS3's two ribbons and sparkles, above; the wave Still holds misc.z), in the accent's colour.
vec3 xmb_background(vec2 uv, float aspect, vec3 picture)
{
	const vec3 centre = pc.theme.rgb;
	const vec3 middle = centre * 0.54;
	const vec3 edge = centre * 0.25;
	const float r = length((uv - vec2(0.5, 0.45)) / (vec2(0.5, 0.55) * 1.41421356));
	vec3 col = r < 0.55 ? mix(centre, middle, r / 0.55) : mix(middle, edge, clamp((r - 0.55) / 0.45, 0.0, 1.0));
	col = mix(col, picture * 0.62, clamp(pc.scrim.x, 0.0, 1.0));

	const float t = pc.misc.z;
	const float x = uv.x * 1080.0 * aspect;
	const float y = uv.y * 1080.0;
	const float ribbon = wave_ribbon(x, y, t, 0.0, 24) + 0.55 * wave_ribbon(x, y, t, 1.0, 14);
	col = mix(col, pc.accent.rgb, clamp(ribbon * pc.accent.w, 0.0, 1.0));
	if (y > 330.0 && y < 820.0)
	{
		const float sp = wave_sparkles(x, y, t, 15.0, 46.0, 1.0) + wave_sparkles(x, y, t, -10.0, 58.0, 2.0) + wave_sparkles(x, y, t, 6.0, 37.0, 3.0);
		col += mix(pc.accent.rgb, vec3(1.0), 0.65) * sp * 0.85 * pc.accent.w / 0.62;
	}
	return col;
}

void main()
{
	const vec2 uv = v_uv;
	const float aspect = pc.screen.x * pc.screen.w;
	const vec3 deep = vec3(0.020, 0.027, 0.055);

	vec3 col = mix(art(u_a_sharp, u_a_blur, pc.a_xf, uv, pc.mixp.y), art(u_b_sharp, u_b_blur, pc.b_xf, uv, pc.mixp.y), pc.mixp.x);

	// The grade: a little less colour and a little darker than the picture, so that white text has room.
	col = mix(vec3(shelf_luma(col)), col, pc.mixp.w) * pc.mixp.z;

	if (pc.theme.w > 0.5)
	{
		// The XMB: its own background, dimmed towards a dark shade of the theme, the vignette, the dither.
		col = xmb_background(uv, aspect, col);
		col = mix(col, pc.theme.rgb * 0.18, pc.misc.y);
		const vec2 cv = (uv - 0.5) * vec2(aspect, 1.0);
		col *= 1.0 - pc.scrim.w * smoothstep(0.55, 1.35, length(cv));
		col += shelf_dither(gl_FragCoord.xy) / 255.0;
		o_color = vec4(shelf_out(max(col, vec3(0.0)), pc.misc.x), 1.0);
		return;
	}

	// The scrims: three soft ramps towards the deep colour.
	const float left = pc.scrim.x * (1.0 - smoothstep(0.0, 0.78, uv.x));
	const float bottom = pc.scrim.y * smoothstep(0.38, 1.0, uv.y);
	const float top = pc.scrim.z * (1.0 - smoothstep(0.0, 0.22, uv.y));
	const float scrim = 1.0 - (1.0 - left * left * (3.0 - 2.0 * left)) * (1.0 - bottom) * (1.0 - top);
	col = mix(col, deep, clamp(scrim, 0.0, 1.0));

	// The glow: light in the selection's colour rising from behind the rail.
	const vec2 g = (uv - vec2(0.20, pc.misc.w)) * vec2(aspect, 1.0);
	const float glow = exp(-dot(g, g) * 2.6);
	col += pc.accent.rgb * glow * pc.accent.w;

	col = mix(col, deep, pc.misc.y);

	// The vignette.
	const vec2 c = (uv - 0.5) * vec2(aspect, 1.0);
	col *= 1.0 - pc.scrim.w * smoothstep(0.55, 1.35, length(c));

	col += shelf_dither(gl_FragCoord.xy) / 255.0;
	o_color = vec4(shelf_out(max(col, vec3(0.0)), pc.misc.x), 1.0);
}
