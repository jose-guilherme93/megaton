#version 450
// FXAA 3.11 (the classic one-pass edge-aware filter, after Timothy Lottes' public-domain reference), plus an optional
// unsharp step that gives back the little detail the filter's blur removes. The game has no antialiasing of its own
// (Direct3D 9 without MSAA), so this runs on the finished picture: the renderer draws it into the swapchain from the
// game's back buffer, at 1:1, before the menu and the stats panel are composited on top.
layout(location = 0) in vec2 vUV;
layout(location = 0) out vec4 oColor;

layout(set = 0, binding = 0) uniform sampler2D uSrc;

layout(push_constant) uniform Push
{
    vec2 rcp;          // one texel, in texture coordinates
    float sharpen;     // 0 = plain FXAA, ~0.2 = a light unsharp mask
    float pad;
} pc;

const float kReduceMin = 1.0 / 128.0;
const float kReduceMul = 1.0 / 8.0;
const float kSpanMax = 8.0;

float luma(vec3 c) { return dot(c, vec3(0.299, 0.587, 0.114)); }

void main()
{
    const vec3 rgbNW = texture(uSrc, vUV + vec2(-1.0, -1.0) * pc.rcp).rgb;
    const vec3 rgbNE = texture(uSrc, vUV + vec2( 1.0, -1.0) * pc.rcp).rgb;
    const vec3 rgbSW = texture(uSrc, vUV + vec2(-1.0,  1.0) * pc.rcp).rgb;
    const vec3 rgbSE = texture(uSrc, vUV + vec2( 1.0,  1.0) * pc.rcp).rgb;
    const vec4 rgbaM = texture(uSrc, vUV);

    const float lNW = luma(rgbNW), lNE = luma(rgbNE), lSW = luma(rgbSW), lSE = luma(rgbSE), lM = luma(rgbaM.rgb);
    const float lMin = min(lM, min(min(lNW, lNE), min(lSW, lSE)));
    const float lMax = max(lM, max(max(lNW, lNE), max(lSW, lSE)));
    const float range = lMax - lMin;

    vec3 res = rgbaM.rgb;
    if (range >= max(0.0312, lMax * 0.125))            // this pixel is on an edge worth filtering
    {
        vec2 dir = vec2(-((lNW + lNE) - (lSW + lSE)), ((lNW + lSW) - (lNE + lSE)));
        const float dirReduce = max((lNW + lNE + lSW + lSE) * (0.25 * kReduceMul), kReduceMin);
        const float rcpDirMin = 1.0 / (min(abs(dir.x), abs(dir.y)) + dirReduce);
        dir = clamp(dir * rcpDirMin, vec2(-kSpanMax), vec2(kSpanMax)) * pc.rcp;

        const vec3 rgbA = 0.5 * (texture(uSrc, vUV + dir * (1.0 / 3.0 - 0.5)).rgb +
                                 texture(uSrc, vUV + dir * (2.0 / 3.0 - 0.5)).rgb);
        const vec3 rgbB = rgbA * 0.5 + 0.25 * (texture(uSrc, vUV + dir * -0.5).rgb +
                                               texture(uSrc, vUV + dir *  0.5).rgb);
        const float lB = luma(rgbB);
        res = (lB < lMin || lB > lMax) ? rgbA : rgbB;
    }

    if (pc.sharpen > 0.0)                              // unsharp mask against the 4-neighbour average
    {
        const vec3 blur = 0.25 * (texture(uSrc, vUV + vec2(-1.0, 0.0) * pc.rcp).rgb +
                                  texture(uSrc, vUV + vec2( 1.0, 0.0) * pc.rcp).rgb +
                                  texture(uSrc, vUV + vec2(0.0, -1.0) * pc.rcp).rgb +
                                  texture(uSrc, vUV + vec2(0.0,  1.0) * pc.rcp).rgb);
        res = clamp(res + (res - blur) * pc.sharpen, 0.0, 1.0);
    }

    oColor = vec4(res, rgbaM.a);
}
