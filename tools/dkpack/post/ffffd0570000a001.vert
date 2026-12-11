#version 450
/* A triangle over the viewport; vT runs 0..1, rows top first. */
layout(std140, binding = 0) uniform PostU { vec4 u_a; vec4 u_b; vec4 u_c; };
layout(location = 0) out vec2 vT;
void main() {
    vec2 t = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));
    vT = t;
    vec2 p = t * 2.0 - 1.0;
    if (u_c.z != 0.0)
        p.y = -p.y;
    gl_Position = vec4(p, 0.0, 1.0);
}
