#version 450
// One textured quad per window. No vertex buffers: corners come from
// gl_VertexIndex (triangle strip 0..3), the rectangle from push constants.
layout(push_constant) uniform Push {
    vec4 rect;  // x0, y0, x1, y1 in normalized device coordinates
} pc;

layout(location = 0) out vec2 uv;

void main()
{
    vec2 corner = vec2(gl_VertexIndex & 1, gl_VertexIndex >> 1);
    uv = corner;
    gl_Position = vec4(mix(pc.rect.xy, pc.rect.zw, corner), 0.0, 1.0);
}
