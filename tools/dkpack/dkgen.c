/* dkgen -- the deko3d shader pack's sources (docs/decisions/0011).
 *
 *   dkgen <outdir> <progcache.bin>...
 *
 * Writes the uam-ready GLSL of every program the progcache files list (the
 * GL and Vulkan renderers append one record per program they build) as
 * <outdir>/<key>.vert|.frag, <key> the 16-hex-digit nv2a_dk_key of the
 * text: what nv2a_dk.c looks up at run time. A text met twice is written
 * once. Built and run on the host by tools/dkpack.sh. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <sys/stat.h>

#include "gl_vsh.h"
#include "gl_psh.h"
#include "nv2a_dk_glsl.h"

#define PROG_REC_MAGIC 0x4350564Eu              /* nv2a_gl.c's ProgRec */
typedef struct {
    uint32_t   magic, xform, vp_start, slots;
    Nv2aPshKey pk;
    uint32_t   prog[136][4];
} ProgRec;

static char vsrc[320 * 1024], fsrc[64 * 1024];

static int put(const char *dir, const char *glsl, uint32_t stage, int flipy, int *fresh)
{
    char *t = nv2a_dk_glsl(glsl, flipy), path[1024];
    struct stat st;
    FILE *o;
    if (!t)
        return -1;
    snprintf(path, sizeof path, "%s/%016llx.%s", dir,
             (unsigned long long)nv2a_dk_key(t, stage), stage == DK_STAGE_VERT ? "vert" : "frag");
    *fresh = stat(path, &st) != 0;
    if (*fresh) {
        if (!(o = fopen(path, "w"))) {
            perror(path);
            free(t);
            return -1;
        }
        fputs(t, o);
        fclose(o);
    }
    free(t);
    return 0;
}

int main(int argc, char **argv)
{
    int a, recs = 0, bad = 0, nv = 0, nf = 0;
    if (argc < 3) {
        fprintf(stderr, "usage: dkgen <outdir> <progcache.bin>...\n");
        return 2;
    }
    nv2a_shader_vk = 1;
    nv2a_shader_ffp_ext = 1;               /* texgen, texture matrices, lighting */
    for (a = 2; a < argc; a++) {
        FILE *f = fopen(argv[a], "rb");
        ProgRec r;
        if (!f) {
            perror(argv[a]);
            continue;
        }
        while (fread(&r, sizeof r, 1, f) == 1) {
            size_t n;
            int fresh;
            recs++;
            if (r.magic != PROG_REC_MAGIC) { bad++; continue; }
            n = (size_t)snprintf(vsrc, sizeof vsrc, "%s", nv2a_gl_vsh_prelude());
            if (r.xform == 2) {
                int k = nv2a_gl_vsh_program((const uint32_t (*)[4])r.prog,
                                            r.slots ? r.slots : 136, r.vp_start,
                                            vsrc + n, sizeof vsrc - n);
                if (k < 0) { bad++; continue; }
                n += (size_t)k;
                snprintf(vsrc + n, sizeof vsrc - n, "%s", nv2a_gl_vsh_main_program());
            } else {
                snprintf(vsrc + n, sizeof vsrc - n, "%s", nv2a_gl_vsh_fixed());
            }
            if (nv2a_gl_psh(&r.pk, fsrc, sizeof fsrc) < 0) { bad++; continue; }
            /* Both forms of the vertex shader: clip y as generated and
             * turned over (RECOMP_DK_FLIPY picks at run time). */
            if (put(argv[1], vsrc, DK_STAGE_VERT, 0, &fresh) < 0) return 1;
            nv += fresh;
            if (put(argv[1], vsrc, DK_STAGE_VERT, 1, &fresh) < 0) return 1;
            nv += fresh;
            if (put(argv[1], fsrc, DK_STAGE_FRAG, 0, &fresh) < 0) return 1;
            nf += fresh;
        }
        fclose(f);
    }
    printf("dkgen: %d records (%d unusable): %d new vertex, %d new fragment sources\n",
           recs, bad, nv, nf);
    return 0;
}
