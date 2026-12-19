#version 450
// Opaque windows get alpha forced to 1 by the image view swizzle,
// so a single premultiplied-alpha blend state handles every window.
layout(set = 0, binding = 0) uniform sampler2D tex;
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 color;

void main()
{
    color = texture(tex, uv);
}
