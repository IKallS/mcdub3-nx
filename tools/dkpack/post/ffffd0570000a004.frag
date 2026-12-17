#version 450
/* FSR 1.0 RCAS: contrast-adaptive sharpening of EASU's output, with RCAS's
 * noise removal (FSR_RCAS_DENOISE): grain and dithering are not sharpened.
 *   u_b: the input's size in texels (xy)
 *   u_c: y noise removal on, w strength, exp2(-stops) (0 = none) */
layout(binding = 0) uniform sampler2D u_tex;
layout(std140, binding = 0) uniform PostU { vec4 u_a; vec4 u_b; vec4 u_c; };
layout(location = 0) in vec2 vT;
layout(location = 0) out vec4 o;
vec3 T(ivec2 p) { return texelFetch(u_tex, clamp(p, ivec2(0), ivec2(u_b.xy) - 1), 0).rgb; }
float LU(vec3 c) { return c.b * 0.5 + (c.r * 0.5 + c.g); }
void main() {
    ivec2 p = ivec2(min(floor(vT * u_b.xy), u_b.xy - 1.0));
    vec3 b = T(p + ivec2(0, -1)), d = T(p + ivec2(-1, 0)), e = T(p);
    vec3 f = T(p + ivec2(1, 0)), h = T(p + ivec2(0, 1));
    vec3 mn4 = min(min(b, d), min(f, h)), mx4 = max(max(b, d), max(f, h));
    vec3 hitMin = min(mn4, e) / max(4.0 * mx4, vec3(1e-5));
    vec3 hitMax = (1.0 - max(mx4, e)) / min(4.0 * mn4 - 4.0, vec3(-1e-5));
    vec3 lobeC = max(-hitMin, hitMax);
    float lobe = max(-(0.25 - 1.0 / 16.0), min(max(lobeC.r, max(lobeC.g, lobeC.b)), 0.0)) * u_c.w;
    if (u_c.y > 0.0) {
        float bL = LU(b), dL = LU(d), eL = LU(e), fL = LU(f), hL = LU(h);
        float nz = abs(0.25 * (bL + dL + fL + hL) - eL);
        float rng = max(max(max(bL, dL), max(eL, fL)), hL) - min(min(min(bL, dL), min(eL, fL)), hL);
        nz = clamp(nz / max(rng, 1e-5), 0.0, 1.0);
        lobe *= -0.5 * nz + 1.0;
    }
    o = vec4((lobe * (b + d + f + h) + e) / (4.0 * lobe + 1.0), 1.0);
}
