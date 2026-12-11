/* dk_osd.h -- the on-screen stats line (RECOMP_OSD=1), see dk_osd.c. */
#ifndef DK_OSD_H
#define DK_OSD_H

#include <stddef.h>
#include <stdint.h>

/* Start the samplers (one thread per application core). */
void dk_osd_start(void);
/* The line: "60 FPS  52C  CPU 85 40 12%  GPU 70%". */
int dk_osd_format(char *out, size_t n, float fps);
/* The line in a 5x7 font into px (w x h, B8G8R8A8, h >= 9); the width used. */
int dk_osd_render(const char *text, uint32_t *px, int w, int h);

#endif
