// license:GPLv3+
// YARG + VPX integration (AR show mode): last pass, makes the swapchain image transparent where nothing was drawn so
// that the camera image (a layer below) shows. Colors are kept there with alpha 0: with premultiplied compositing they
// are added to the camera image, so light halos and bloom glow over the real room.

$input v_texcoord0

#include "common.sh"

SAMPLER2D(tex_fb_unfiltered, 0); // Tonemapped frame
SAMPLER2D(tex_depth,         4); // Depth buffer

void main()
{
	float depth = texNoLod(tex_depth, v_texcoord0).x;
	vec3 color = texNoLod(tex_fb_unfiltered, v_texcoord0).rgb;
	gl_FragColor = vec4(color, depth >= 1.0 ? 0.0 : 1.0);
}
