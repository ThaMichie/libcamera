/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * rgb_to_yuv.frag - RGB to semi-planar YUV 4:2:0 conversion
 *
 * Reads the debayered RGB texture and writes one plane of NV12/NV21:
 * - luma pass (chroma = 0.0): full size render target with one channel (R8),
 *   one luma sample per fragment;
 * - chroma pass (chroma = 1.0): half size render target with two channels
 *   (GR88), Cb and Cr in the order of the format. Each fragment centre falls
 *   between four RGB texels, which a linearly filtered texture averages.
 *
 * Full-range BT.601 (sYCC), as the CPU debayer produces.
 */

#ifdef GL_ES
precision mediump float;
#endif

varying vec2 textureOut;

uniform sampler2D tex_rgb;
uniform float chroma;
uniform float swap_uv;

void main(void)
{
	vec3 rgb = texture2D(tex_rgb, textureOut).rgb;

	if (chroma < 0.5) {
		float y = dot(rgb, vec3(0.299, 0.587, 0.114));
		gl_FragColor = vec4(y, 0.0, 0.0, 1.0);
	} else {
		float u = dot(rgb, vec3(-0.168736, -0.331264, 0.5)) + 0.5;
		float v = dot(rgb, vec3(0.5, -0.418688, -0.081312)) + 0.5;
		gl_FragColor = swap_uv < 0.5 ? vec4(u, v, 0.0, 1.0)
					     : vec4(v, u, 0.0, 1.0);
	}
}
