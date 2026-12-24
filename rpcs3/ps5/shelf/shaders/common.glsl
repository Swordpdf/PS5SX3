// RPCS3-PS5 launcher: what every shader shares.
// SPDX-License-Identifier: GPL-2.0-only

// Screen-space dither against banding in the dark gradients (+-0.5 of an 8-bit step).
float shelf_dither(vec2 p)
{
	return fract(52.9829189 * fract(dot(p, vec2(0.06711056, 0.00583715)))) - 0.5;
}

float shelf_luma(vec3 c)
{
	return dot(c, vec3(0.2126, 0.7152, 0.0722));
}

// The UI's colours are written for a UNORM target (blending in the encoded values). Where the display's only format is
// sRGB, the colour goes through the sRGB decode first so that the hardware's encode gives it back.
vec3 shelf_out(vec3 c, float srgb_out)
{
	if (srgb_out < 0.5)
	{
		return c;
	}

	return mix(c / 12.92, pow((c + 0.055) / 1.055, vec3(2.4)), step(vec3(0.04045), c));
}
