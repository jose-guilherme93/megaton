#version 450
// The fullscreen pass that carries the anti-aliasing: one triangle that covers the viewport, with the texture
// coordinate running 0..1 across it (the renderer sets the viewport to the picture's rect, so the letterbox bars are
// cleared and never sampled).
layout(location = 0) out vec2 vUV;

void main()
{
    const vec2 p = vec2(float((gl_VertexIndex << 1) & 2), float(gl_VertexIndex & 2));
    vUV = p;
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
