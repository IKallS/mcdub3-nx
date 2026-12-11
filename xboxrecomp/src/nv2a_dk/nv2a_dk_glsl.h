/* nv2a_dk_glsl.h -- the deko3d shader dialect and the pack's key.
 *
 * The shader generators (nv2a_gl/gl_vsh.c, gl_psh.c) write Vulkan GLSL with
 * nv2a_shader_vk set. uam, deko3d's compiler, takes the same GLSL with two
 * differences: no descriptor sets (`set = N,` goes) and gl_InstanceID for
 * gl_InstanceIndex. A program is found in dkshaders.bin by the hash of its
 * final text and stage, so the pack tool (tools/dkpack) and the renderer
 * must agree on both: they share this header. docs/decisions/0011. */
#ifndef NV2A_DK_GLSL_H
#define NV2A_DK_GLSL_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define DK_PACK_MAGIC 0x4B53484Bu      /* "KHSK": one record per stage */
#define DK_STAGE_VERT 0u
#define DK_STAGE_FRAG 1u

/* nv2a_clip's y, as gl_vsh.c writes it, and turned over (flipy). */
#define DK_CLIP_Y      "sw.y * u_surf.y - w,"
#define DK_CLIP_Y_FLIP "w - sw.y * u_surf.y,"

/* The Vulkan GLSL rewritten for uam, in a new malloc'd string. flipy turns
 * clip y over: deko3d's window origin is the upper left as in Vulkan, but
 * clip y = +1 lands on the top row, as in GL under ARB_clip_control
 * (docs/decisions/0011). */
static inline char *nv2a_dk_glsl(const char *src, int flipy)
{
    size_t n = strlen(src);
    char *o = (char *)malloc(n + 64);
    const char *p = src;
    char *q = o;
    if (!o)
        return NULL;
    while (*p) {
        if (flipy && !strncmp(p, DK_CLIP_Y, sizeof DK_CLIP_Y - 1)) {
            memcpy(q, DK_CLIP_Y_FLIP, sizeof DK_CLIP_Y_FLIP - 1);
            q += sizeof DK_CLIP_Y_FLIP - 1;
            p += sizeof DK_CLIP_Y - 1;
            continue;
        }
        if (!strncmp(p, "set", 3) && (p == src || !((p[-1] >= 'a' && p[-1] <= 'z') || p[-1] == '_'))) {
            const char *r = p + 3;
            while (*r == ' ') r++;
            if (*r == '=') {
                r++;
                while (*r == ' ') r++;
                if (*r >= '0' && *r <= '9') {
                    while (*r >= '0' && *r <= '9') r++;
                    while (*r == ' ') r++;
                    if (*r == ',') {
                        r++;
                        while (*r == ' ') r++;
                        p = r;
                        continue;
                    }
                }
            }
        }
        if (!strncmp(p, "gl_InstanceIndex", 16)) {
            memcpy(q, "gl_InstanceID", 13);
            q += 13;
            p += 16;
            continue;
        }
        *q++ = *p++;
    }
    *q = 0;
    return o;
}

static inline uint64_t nv2a_dk_key(const char *text, uint32_t stage)
{
    uint64_t h = 1469598103934665603ull ^ stage;
    const unsigned char *p = (const unsigned char *)text;
    while (*p)
        h = (h ^ *p++) * 1099511628211ull;
    return h ? h : 1;
}

#endif
