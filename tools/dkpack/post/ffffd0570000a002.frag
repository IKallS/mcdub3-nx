#version 450
/* FXAA 3.11 (Lottes) and contrast-adaptive sharpening where there is no
 * edge, scaling the picture to the viewport in the same step (nv2a_gl.c's
 * present pass).
 *   u_a: one texel (xy), the last drawn texel centre (zw)
 *   u_b: the drawn picture: u0 u1 v0 v1
 *   u_c: x CAS weight (0 = none), y FXAA on */
layout(binding = 0) uniform sampler2D u_tex;
layout(std140, binding = 0) uniform PostU { vec4 u_a; vec4 u_b; vec4 u_c; };
layout(location = 0) in vec2 vT;
layout(location = 0) out vec4 o;
vec3 S(vec2 p) { return texture(u_tex, clamp(p, 0.5 * u_a.xy, u_a.zw)).rgb; }
float L(vec3 c) { return dot(c, vec3(0.299, 0.587, 0.114)); }
float LA(vec2 p) { return L(S(p)); }
void main() {
    vec2 r = u_a.xy;
    vec2 uv = vec2(mix(u_b.x, u_b.y, vT.x), mix(u_b.z, u_b.w, vT.y));
    vec3 cM = S(uv);
    vec3 cn = S(uv + vec2(0.0, -r.y)), cs = S(uv + vec2(0.0, r.y));
    vec3 ce = S(uv + vec2(r.x, 0.0)), cw = S(uv + vec2(-r.x, 0.0));
    float m = L(cM), n = L(cn), s = L(cs), e = L(ce), w = L(cw);
    float lo = min(m, min(min(n, s), min(e, w)));
    float hi = max(m, max(max(n, s), max(e, w)));
    float range = hi - lo;
    if (u_c.y == 0.0 || range < max(0.0312, hi * 0.125)) {
        if (u_c.x > 0.0) {
            vec3 mn = min(cM, min(min(cn, cs), min(ce, cw)));
            vec3 mx = max(cM, max(max(cn, cs), max(ce, cw)));
            vec3 amp = sqrt(clamp(min(mn, 1.0 - mx) / max(mx, vec3(1e-4)), 0.0, 1.0));
            vec3 wt = -amp * u_c.x;
            cM = clamp((cM + wt * (cn + cs + ce + cw)) / (1.0 + 4.0 * wt), 0.0, 1.0);
        }
        o = vec4(cM, 1.0);
        return;
    }
    float nw = LA(uv + vec2(-r.x, -r.y)), ne = LA(uv + vec2(r.x, -r.y));
    float sw = LA(uv + vec2(-r.x, r.y)), se = LA(uv + vec2(r.x, r.y));
    float eh = abs(nw + sw - 2.0 * w) + 2.0 * abs(n + s - 2.0 * m) + abs(ne + se - 2.0 * e);
    float ev = abs(nw + ne - 2.0 * n) + 2.0 * abs(w + e - 2.0 * m) + abs(sw + se - 2.0 * s);
    bool horz = eh >= ev;
    float a = horz ? n : w, b = horz ? s : e;
    float ga = a - m, gb = b - m;
    bool sideA = abs(ga) >= abs(gb);
    float grad = 0.25 * max(abs(ga), abs(gb));
    float stp = horz ? r.y : r.x;
    float side = sideA ? a : b;
    if (sideA) stp = -stp;
    float mid = 0.5 * (m + side);
    vec2 p0 = uv, dir = horz ? vec2(r.x, 0.0) : vec2(0.0, r.y);
    if (horz) p0.y += 0.5 * stp; else p0.x += 0.5 * stp;
    vec2 pn = p0 - dir, pp = p0 + dir;
    float en = LA(pn) - mid, ep = LA(pp) - mid;
    bool dn = abs(en) >= grad, dp = abs(ep) >= grad;
    const float Q[8] = float[](1.0, 1.0, 1.5, 2.0, 2.0, 2.0, 4.0, 8.0);
    for (int i = 0; i < 8 && !(dn && dp); i++) {
        if (!dn) { pn -= dir * Q[i]; en = LA(pn) - mid; dn = abs(en) >= grad; }
        if (!dp) { pp += dir * Q[i]; ep = LA(pp) - mid; dp = abs(ep) >= grad; }
    }
    float distN = horz ? uv.x - pn.x : uv.y - pn.y;
    float distP = horz ? pp.x - uv.x : pp.y - uv.y;
    bool nearN = distN < distP;
    float dist = min(distN, distP), span = distN + distP;
    bool good = ((nearN ? en : ep) < 0.0) != (m - mid < 0.0);
    float off = good ? 0.5 - dist / span : 0.0;
    float avg = (2.0 * (n + s + e + w) + nw + ne + sw + se) / 12.0;
    float sp = clamp(abs(avg - m) / range, 0.0, 1.0);
    sp = (-2.0 * sp + 3.0) * sp * sp;
    off = max(off, sp * sp * 0.75);
    vec2 f = uv;
    if (horz) f.y += off * stp; else f.x += off * stp;
    o = vec4(S(f), 1.0);
}
