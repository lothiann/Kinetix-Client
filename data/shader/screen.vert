#ifdef TW_VULKAN
layout(location = 0) out vec2 vUv;
#else
out vec2 vUv;
uniform float uFlip;
#endif

void main()
{
#ifdef TW_VULKAN
	int index = gl_VertexIndex;
#else
	int index = gl_VertexID;
#endif
	vec2 uv = vec2((index << 1) & 2, index & 2);
	gl_Position = vec4(2.0 * uv - 1.0, 0.0, 1.0);
	vUv = uv;
#ifndef TW_VULKAN
	// GL framebuffer textures store our first row at v=0. Only flip on display.
	vUv.y = mix(uv.y, 1.0 - uv.y, uFlip);
#endif
}
