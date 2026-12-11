#version 450
/* FSR 1.0 EASU: the picture up to the viewport's size, edge-adaptive
 * Lanczos-2 (nv2a_gl.c's, after AMD's ffx_fsr1.h).
 *   u_a: in/out per axis (xy), 0.5 * in/out - 0.5 (zw)
 *   u_b: the picture's size in texels (xy), the viewport's (zw) */
layout(binding = 0) uniform sampler2D u_tex;
layout(std140, binding = 0) uniform PostU { vec4 u_a; vec4 u_b; vec4 u_c; };
layout(location = 0) in vec2 vT;
layout(location = 0) out vec4 o;
vec3 T(ivec2 p) { return texelFetch(u_tex, clamp(p, ivec2(0), ivec2(u_b.xy) - 1), 0).rgb; }
float LU(vec3 c) { return c.b * 0.5 + (c.r * 0.5 + c.g); }
void setF(inout vec2 dir, inout float len, float w,
          float lA, float lB, float lC, float lD, float lE) {
    float lenX = 1.0 / max(max(abs(lD - lC), abs(lC - lB)), 1.0 / 32768.0);
    float dirX = lD - lB;
    dir.x += dirX * w;
    lenX = clamp(abs(dirX) * lenX, 0.0, 1.0); lenX *= lenX;
    len += lenX * w;
    float lenY = 1.0 / max(max(abs(lE - lC), abs(lC - lA)), 1.0 / 32768.0);
    float dirY = lE - lA;
    dir.y += dirY * w;
    lenY = clamp(abs(dirY) * lenY, 0.0, 1.0); lenY *= lenY;
    len += lenY * w;
}
void tap(inout vec3 aC, inout float aW, vec2 off, vec2 dir, vec2 len2,
         float lob, float clp, vec3 c) {
    vec2 v = vec2(off.x * dir.x + off.y * dir.y, off.y * dir.x - off.x * dir.y) * len2;
    float d2 = min(dot(v, v), clp);
    float wB = 0.4 * d2 - 1.0, wA = lob * d2 - 1.0;
    wB *= wB; wA *= wA;
    wB = 1.5625 * wB - 0.5625;
    float w = wB * wA;
    aC += c * w; aW += w;
}
void main() {
    vec2 px = min(floor(vT * u_b.zw), u_b.zw - 1.0);
    vec2 pp = px * u_a.xy + u_a.zw;
    vec2 fp = floor(pp);
    pp -= fp;
    ivec2 i = ivec2(fp);
    vec3 bC = T(i + ivec2(0, -1)), cC = T(i + ivec2(1, -1));
    vec3 eC = T(i + ivec2(-1, 0)), fC = T(i), gC = T(i + ivec2(1, 0)), hC = T(i + ivec2(2, 0));
    vec3 iC = T(i + ivec2(-1, 1)), jC = T(i + ivec2(0, 1)), kC = T(i + ivec2(1, 1)), lC = T(i + ivec2(2, 1));
    vec3 nC = T(i + ivec2(0, 2)), oC = T(i + ivec2(1, 2));
    float bL = LU(bC), cL = LU(cC), eL = LU(eC), fL = LU(fC), gL = LU(gC), hL = LU(hC);
    float iL = LU(iC), jL = LU(jC), kL = LU(kC), lL = LU(lC), nL = LU(nC), oL = LU(oC);
    vec2 dir = vec2(0.0);
    float len = 0.0;
    setF(dir, len, (1.0 - pp.x) * (1.0 - pp.y), bL, eL, fL, gL, jL);
    setF(dir, len, pp.x * (1.0 - pp.y),         cL, fL, gL, hL, kL);
    setF(dir, len, (1.0 - pp.x) * pp.y,         fL, iL, jL, kL, nL);
    setF(dir, len, pp.x * pp.y,                 gL, jL, kL, lL, oL);
    float dirR = dot(dir, dir);
    bool zro = dirR < 1.0 / 32768.0;
    dirR = zro ? 1.0 : inversesqrt(dirR);
    dir.x = zro ? 1.0 : dir.x;
    dir *= dirR;
    len = len * 0.5; len *= len;
    float stretch = dot(dir, dir) / max(abs(dir.x), abs(dir.y));
    vec2 len2 = vec2(1.0 + (stretch - 1.0) * len, 1.0 - 0.5 * len);
    float lob = 0.5 + ((1.0 / 4.0 - 0.04) - 0.5) * len;
    float clp = 1.0 / lob;
    vec3 mn4 = min(min(fC, gC), min(jC, kC)), mx4 = max(max(fC, gC), max(jC, kC));
    vec3 aC = vec3(0.0);
    float aW = 0.0;
    tap(aC, aW, vec2( 0.0, -1.0) - pp, dir, len2, lob, clp, bC);
    tap(aC, aW, vec2( 1.0, -1.0) - pp, dir, len2, lob, clp, cC);
    tap(aC, aW, vec2(-1.0,  1.0) - pp, dir, len2, lob, clp, iC);
    tap(aC, aW, vec2( 0.0,  1.0) - pp, dir, len2, lob, clp, jC);
    tap(aC, aW, vec2( 0.0,  0.0) - pp, dir, len2, lob, clp, fC);
    tap(aC, aW, vec2(-1.0,  0.0) - pp, dir, len2, lob, clp, eC);
    tap(aC, aW, vec2( 1.0,  1.0) - pp, dir, len2, lob, clp, kC);
    tap(aC, aW, vec2( 2.0,  1.0) - pp, dir, len2, lob, clp, lC);
    tap(aC, aW, vec2( 2.0,  0.0) - pp, dir, len2, lob, clp, hC);
    tap(aC, aW, vec2( 1.0,  0.0) - pp, dir, len2, lob, clp, gC);
    tap(aC, aW, vec2( 1.0,  2.0) - pp, dir, len2, lob, clp, oC);
    tap(aC, aW, vec2( 0.0,  2.0) - pp, dir, len2, lob, clp, nC);
    o = vec4(min(mx4, max(mn4, aC / aW)), 1.0);
}
