/* dk_osd.c -- the on-screen stats line (RECOMP_OSD=1): FPS, SoC temperature,
 * load of the three application cores and of the GPU, drawn small in a
 * corner by nv2a_dk.c.
 *
 *   CPU   idle ticks of each core, read by a thread pinned to it (the kernel
 *         only reports the calling thread's core), every half second
 *   temp  ts, the SoC sensor (TMP451 external), as sys-clk reads it
 *   GPU   nvgpu's PMU load (NVGPU_GPU_IOCTL_PMU_GET_GPU_LOAD), as Status
 *         Monitor reads it; "--" where the service refuses
 */
#include "dk_osd.h"

#include <switch.h>
#include <stdio.h>
#include <string.h>

#define OSD_CORES 3
static volatile int s_cpu[OSD_CORES] = { -1, -1, -1 };
static volatile int s_temp = -1000;    /* degrees C, -1000: unknown */
static volatile int s_gpu = -1;        /* percent, -1: unknown */
static Thread s_thr[OSD_CORES];
static int s_started;

static void sampler(void *arg)
{
    int core = (int)(intptr_t)arg;
    u64 idle0 = 0, tick0 = 0;
    TsSession ts;
    int have_ts = 0, ts_old = 0;
    u32 nvfd = 0;
    int have_gpu = 0;

    if (core == OSD_CORES - 1) {
        if (R_SUCCEEDED(tsInitialize())) {
            if (hosversionAtLeast(10, 0, 0) && R_SUCCEEDED(tsOpenSession(&ts, TsDeviceCode_LocationExternal)))
                have_ts = 1;
            else
                ts_old = 1;
        }
        if (R_SUCCEEDED(nvInitialize()) && R_SUCCEEDED(nvOpen(&nvfd, "/dev/nvhost-ctrl-gpu")))
            have_gpu = 1;
    }
    for (;;) {
        u64 idle = 0, tick = armGetSystemTick();
        if (R_SUCCEEDED(svcGetInfo(&idle, InfoType_IdleTickCount, INVALID_HANDLE, (u64)core))
            && tick0 && tick > tick0) {
            u64 di = idle - idle0, dt = tick - tick0;
            int busy = 100 - (int)(di * 100 / dt);
            s_cpu[core] = busy < 0 ? 0 : busy > 100 ? 100 : busy;
        }
        idle0 = idle;
        tick0 = tick;
        if (have_ts) {
            float t;
            if (R_SUCCEEDED(tsSessionGetTemperature(&ts, &t)))
                s_temp = (int)(t + 0.5f);
        } else if (ts_old) {
            s32 t;
            if (R_SUCCEEDED(tsGetTemperature(TsLocation_External, &t)))
                s_temp = t;
        }
        if (have_gpu) {
            u32 load = 0;
            if (R_SUCCEEDED(nvIoctl(nvfd, 0x80044715, &load)))
                s_gpu = (int)(load / 10);
            else
                have_gpu = 0;
        }
        svcSleepThread(500000000ull);
    }
}

void dk_osd_start(void)
{
    int c;
    if (s_started)
        return;
    s_started = 1;
    for (c = 0; c < OSD_CORES; c++)
        if (R_SUCCEEDED(threadCreate(&s_thr[c], sampler, (void *)(intptr_t)c, NULL, 0x4000, 0x2C, c)))
            threadStart(&s_thr[c]);
}

int dk_osd_format(char *out, size_t n, float fps)
{
    char t[8], g[8], c[3][6];
    int i;
    if (s_temp > -1000) snprintf(t, sizeof t, "%dC", s_temp); else snprintf(t, sizeof t, "--C");
    if (s_gpu >= 0) snprintf(g, sizeof g, "%d%%", s_gpu); else snprintf(g, sizeof g, "--");
    for (i = 0; i < 3; i++) {
        if (s_cpu[i] >= 0) snprintf(c[i], sizeof c[i], "%d", s_cpu[i]);
        else snprintf(c[i], sizeof c[i], "--");
    }
    return snprintf(out, n, "%.0f FPS  %s  CPU %s %s %s%%  GPU %s", fps, t, c[0], c[1], c[2], g);
}

/* 5x7 glyphs, one byte per row, bit 4 = leftmost column. */
static const struct { char c; unsigned char row[7]; } s_font[] = {
    { '0', { 0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E } },
    { '1', { 0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E } },
    { '2', { 0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F } },
    { '3', { 0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E } },
    { '4', { 0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02 } },
    { '5', { 0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E } },
    { '6', { 0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E } },
    { '7', { 0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08 } },
    { '8', { 0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E } },
    { '9', { 0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C } },
    { 'F', { 0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10 } },
    { 'P', { 0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10 } },
    { 'S', { 0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E } },
    { 'C', { 0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E } },
    { 'U', { 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E } },
    { 'G', { 0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F } },
    { '%', { 0x18, 0x19, 0x02, 0x04, 0x08, 0x13, 0x03 } },
    { '-', { 0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00 } },
    { '.', { 0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C } },
};

int dk_osd_render(const char *text, uint32_t *px, int w, int h)
{
    const uint32_t bg = 0xFF141414u, fg = 0xFFD0D0D0u;
    int i, x = 1, len = (int)strlen(text);
    for (i = 0; i < w * h; i++)
        px[i] = bg;
    for (i = 0; i < len && x + 5 < w; i++, x += 6) {
        size_t k;
        for (k = 0; k < sizeof s_font / sizeof s_font[0]; k++)
            if (s_font[k].c == text[i]) {
                int r, b;
                for (r = 0; r < 7 && r + 1 < h; r++)
                    for (b = 0; b < 5; b++)
                        if (s_font[k].row[r] & (0x10 >> b))
                            px[(r + 1) * w + x + b] = fg;
                break;
            }
    }
    return x + 1 < w ? x + 1 : w;            /* width used */
}
