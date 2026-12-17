/*
 * nv2a_dk.c -- a deko3d renderer for the pushbuffer executor (Switch only).
 *
 * The job of nv2a_gl.c and nv2a_vk.c, on deko3d (docs/decisions/0011): no
 * driver between the renderer and the GPU, command lists written straight
 * into GPU memory. Laid out after nv2a_vk.c, which maps onto deko3d almost
 * one to one (deko3d's defaults are Vulkan's: origin top left, depth 0..1,
 * so the Vulkan dialect of the shader generators fits as it is).
 *
 *   shaders    precompiled: dkshaders.bin beside the NRO (make dkpack),
 *              found by the hash of the program's generated text
 *              (nv2a_dk_glsl.h). A program not in the pack is appended to
 *              progcache.bin, for the next pack, and its draws are skipped.
 *   frames     two in flight; each has a command memory block, a ring for
 *              vertices, indices, uniforms and texture uploads, a block of
 *              image descriptors, and a fence. Images freed during a frame
 *              are destroyed once its fence passes.
 *   images     each in a memory block of its own (surfaces, textures).
 *
 * Not yet (milestone 3): the 2D engine's blits (dk_blit), movie frames,
 * fill, instancing, FXAA / FSR / sharpening, anisotropy.
 *
 * Runtime switches (the GL renderer's names where they mean the same):
 *   RECOMP_GL_SCALE=<k>   render surfaces at k times the title's resolution
 *   RECOMP_GL_TRACE=1     log surfaces, textures and missing programs
 *   RECOMP_GL_TEX_MB=<n>  texture budget (default 256)
 *   RECOMP_OSD=1          FPS, temperature, CPU and GPU load in the top left
 *                         corner (dk_osd.c)
 */
#include "nv2a_dk.h"
#include "nv2a_dk_glsl.h"
#include "dk_osd.h"
#include "../nv2a_gl/gl_psh.h"
#include "../nv2a_gl/gl_vsh.h"
#include "../nv2a_gl/hd_pack.h"
#include "../kernel/nv2a_present.h"
#include "../kernel/nv2a_backend.h"

#include <switch.h>
#include <deko3d.h>

#include <malloc.h>
#include <math.h>
#include <unistd.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>

extern ptrdiff_t xbox_GetMemoryOffset(void);

#define LOGE(...) fprintf(stderr, "  [DK] " __VA_ARGS__)

static int s_state;            /* 0 untried, 1 ready, -1 failed */
static int s_trace;
static uint32_t s_frame;
static uint32_t s_ring_epoch;     /* the uniform ring restarted: earlier ring data may be reused */
static int s_drew_any;
static const uint32_t *s_regs;
static const Nv2aRawBatch *s_batch;

/* Counters for MC3_PERF (nv2a_gl_prof_stats), reset at each report. */
static struct {
    uint64_t draws, drawn, no_prog, no_room, texs, tex_bytes, flushes, ns_draw, ns_tex, cmd_extra;
    uint64_t ns_pre, ns_state, ns_uni, ns_th, ns_vtx, ns_idx, vtx_bytes, idx_bytes, conv_verts, ns_flip;
    uint64_t const_reused;      /* draws that bound the previous draw's constants */
    uint64_t ns_out, ns_fence;
    uint64_t gpu_ns, gpu_post_ns, gpu_frames;   /* GPU timestamps (frame_begin) */
    uint64_t mip_texs;                          /* textures made with their mip chain */
    uint64_t hashed;                            /* bytes through bytes_hash_full */
    uint32_t scrub_stale;                       /* tex_scrub: stale images found */
} s_st;
static uint64_t s_out_mark;

static uint64_t ns_now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

/* ── Device ───────────────────────────────────────────────────────── */

static DkDevice    s_dev;
static DkQueue     s_queue;

/* Presentation: 1280x720, RGBA8, three images. */
#define DK_SC_IMAGES 3
#define DK_SC_W 1280
#define DK_SC_H 720
static DkSwapchain s_swapchain;
static DkMemBlock  s_sc_mem;
static DkImage     s_sc_img[DK_SC_IMAGES];
static DkImageView s_sc_view[DK_SC_IMAGES];

static uint32_t align_up(uint32_t v, uint32_t a) { return (v + a - 1) & ~(a - 1); }

static DkMemBlock block_make(uint32_t size, uint32_t flags)
{
    DkMemBlockMaker mm;
    dkMemBlockMakerDefaults(&mm, s_dev, align_up(size, DK_MEMBLOCK_ALIGNMENT));
    mm.flags = flags;
    return dkMemBlockCreate(&mm);
}

/* The process's free memory: GPU memory blocks come out of it, and
 * dkMemBlockCreate aborts the process when it cannot have one -- the HD
 * pack ran a 768 MB texture budget into it in the menu (2026-12-11).
 * Textures ask mem_room first and do without when it says no. */
/* libnx gives the heap all of the process's memory at start, so the
 * kernel's "used" is always nearly all of it (DK27 refused every texture,
 * 2026-12-11): what is free is inside malloc's heap -- its free blocks
 * plus what sbrk has not handed out yet. */
extern char *fake_heap_end;
static uint64_t mem_free(void)
{
    struct mallinfo mi = mallinfo();
    char *brk = (char *)sbrk(0);
    uint64_t top = brk && brk != (char *)-1 && fake_heap_end > brk ? (uint64_t)(fake_heap_end - brk) : 0;
    return top + (uint64_t)mi.fordblks;
}

static uint32_t s_mem_refused;

/* Room for a block of `size` bytes, keeping 64 MB for everything else. */
static int mem_room(uint64_t size)
{
    if (mem_free() > size + (64ull << 20))
        return 1;
    s_mem_refused++;
    return 0;
}

/* ── Images ───────────────────────────────────────────────────────── */

typedef struct {
    DkMemBlock  mem;
    DkImage     img;           /* never moved: views point at it */
    DkImageView view;
    uint32_t    w, h;
} DkImg;

/* An image in a memory block of its own, aligned as its layout asks.
 * layers: 6 makes a cube map. */
/* Counts images made: a view at the same address may then be another image,
 * and the frame's descriptor cache (desc_add) starts over. */
static uint32_t s_img_gen;
static uint32_t s_img_levels;   /* the next img_make's mip levels (0 = 1); it goes back to 0 */
static DkMsMode s_img_ms;       /* the next img_make's samples (render targets); back to 1x */

static int img_make(DkImg *o, uint32_t w, uint32_t h, uint32_t layers, DkImageFormat fmt,
                    uint32_t flags, uint32_t mem_flags)
{
    DkImageLayoutMaker lm;
    DkImageLayout layout;
    uint64_t size;
    uint32_t align, off;

    dkImageLayoutMakerDefaults(&lm, s_dev);
    lm.flags = flags;
    lm.format = fmt;
    lm.dimensions[0] = w;
    lm.dimensions[1] = h;
    lm.mipLevels = s_img_levels > 1 ? s_img_levels : 1;
    s_img_levels = 0;
    lm.msMode = s_img_ms;
    s_img_ms = DkMsMode_1x;
    if (layers == 6) {
        lm.type = DkImageType_Cubemap;
        lm.dimensions[2] = 6;
    }
    dkImageLayoutInitialize(&layout, &lm);
    size = dkImageLayoutGetSize(&layout);
    align = dkImageLayoutGetAlignment(&layout);
    if (align < DK_MEMBLOCK_ALIGNMENT)
        align = DK_MEMBLOCK_ALIGNMENT;
    /* Textures (no flags) may be refused; render targets are needed. */
    if (!flags && !mem_flags && !mem_room(size + align)) {
        o->mem = NULL;
        return 0;
    }
    o->mem = block_make((uint32_t)size + align, DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image | mem_flags);
    if (!o->mem)
        return 0;
    {
        DkGpuAddr ga = dkMemBlockGetGpuAddr(o->mem);
        off = (uint32_t)(((ga + align - 1) & ~(DkGpuAddr)(align - 1)) - ga);
    }
    dkImageInitialize(&o->img, &layout, o->mem, off);
    dkImageViewDefaults(&o->view, &o->img);
    o->w = w;
    o->h = h;
    s_img_gen++;
    return 1;
}

/* ── Frames in flight ─────────────────────────────────────────────── */

#define DK_FRAMES 2
#define DK_TS_TARGETS 96                  /* render targets timed per frame */
#define DK_TS_BYTES ((3 + DK_TS_TARGETS) * 16)
/* A frame of the menu records over 1 MB of commands, and deko3d wrote past
 * the end of the 1 MB it was given instead of asking for more (DK7's guard:
 * command words in the heap after the block, the game's later malloc
 * crashed). 4 MB holds a frame whole; each block also keeps DK_CMD_SLACK
 * bytes past what deko3d is told, filled with a pattern, and the flip
 * reports how far into it any write went (cmd_slack_check). */
#define DK_CMD_BYTES (4u << 20)
#define DK_CMD_SLACK (256u << 10)
#define DK_SLACK_WORD 0x5AC55AC5u
#define DK_CMD_EXTRA_MAX 64
#define DK_RING_BYTES (32u << 20)
#define DK_MAX_DESC 8192               /* image descriptors per frame */
#define DK_DESC_SIZE 32

typedef struct {
    DkMemBlock cmd_mem;
    DkMemBlock extra[DK_CMD_EXTRA_MAX];   /* command memory the frame grew into */
    uint32_t   nextra;
    DkMemBlock ring;                      /* CPU-written data the frame's commands read */
    uint8_t   *ring_cpu;
    DkGpuAddr  ring_gpu;
    uint32_t   ring_off;
    DkMemBlock desc;                      /* image descriptors */
    uint8_t   *desc_cpu;
    DkGpuAddr  desc_gpu;
    uint32_t   ndesc;
    DkFence    fence;
    int        submitted;
    DkMemBlock ts_mem;                    /* GPU timestamps: start, before post, end,
                                             then one per render target bound */
    int        ts_valid;
    uint32_t   nts;                       /* render-target timestamps this frame */
    uint32_t   ts_key[DK_TS_TARGETS];     /* what each one was: target va */
    uint16_t   ts_w[DK_TS_TARGETS], ts_h[DK_TS_TARGETS];
    uint32_t   ts_draws[DK_TS_TARGETS];
    DkMemBlock *garbage;                  /* image blocks freed during the frame */
    uint32_t   ngarbage, garbage_cap;
} Frame;

static Frame   s_fr[DK_FRAMES];
static Frame  *s_f;
static uint32_t s_fi;
static DkCmdBuf s_cb;

/* Samplers: one descriptor table for the run (256 keys at most). */
#define DK_MAX_SAMPLERS 256
static DkMemBlock s_samp_mem;
static uint8_t   *s_samp_cpu;
static uint32_t   s_samp_key[DK_MAX_SAMPLERS];
static int        s_nsamp;

static void garbage_add(DkMemBlock m)
{
    Frame *f = s_f;
    if (!m)
        return;
    if (f->ngarbage == f->garbage_cap) {
        f->garbage_cap = f->garbage_cap ? f->garbage_cap * 2 : 32;
        f->garbage = (DkMemBlock *)realloc(f->garbage, f->garbage_cap * sizeof *f->garbage);
    }
    f->garbage[f->ngarbage++] = m;
}

static void frame_release(Frame *f)
{
    uint32_t i;
    for (i = 0; i < f->ngarbage; i++)
        dkMemBlockDestroy(f->garbage[i]);
    f->ngarbage = 0;
    for (i = 0; i < f->nextra; i++)
        dkMemBlockDestroy(f->extra[i]);
    f->nextra = 0;
}

/* Command memory: size bytes for deko3d, then the slack, patterned. */
static DkMemBlock cmd_block(uint32_t size)
{
    DkMemBlock m = block_make(size + DK_CMD_SLACK, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
    if (m) {
        volatile uint32_t *w = (volatile uint32_t *)((uint8_t *)dkMemBlockGetCpuAddr(m) + size);
        uint32_t i;
        for (i = 0; i < DK_CMD_SLACK / 4; i++)
            w[i] = DK_SLACK_WORD;
    }
    return m;
}

/* How far past size anything wrote into m's slack (0: nothing); logs a
 * new furthest. The pattern goes back. */
static void cmd_slack_check(DkMemBlock m, uint32_t size)
{
    static uint32_t worst;
    volatile uint32_t *w;
    uint32_t i, last = 0;
    if (!m)
        return;
    w = (volatile uint32_t *)((uint8_t *)dkMemBlockGetCpuAddr(m) + size);
    for (i = 0; i < DK_CMD_SLACK / 4; i++)
        if (w[i] != DK_SLACK_WORD) {
            last = (i + 1) * 4;
            w[i] = DK_SLACK_WORD;
        }
    if (last > worst) {
        worst = last;
        LOGE("command memory: deko3d wrote %u bytes past the %u it was given (furthest yet)\n",
             last, size);
    }
}

/* The command buffer ran out of memory mid-frame: give it another block,
 * kept until the frame's fence passes. */
static uint32_t s_extra_size[DK_FRAMES][DK_CMD_EXTRA_MAX];
static void cmd_add_mem(void *user, DkCmdBuf cb, size_t min)
{
    uint32_t size = DK_CMD_BYTES;
    DkMemBlock m;
    (void)user;
    if (min > size)
        size = align_up((uint32_t)min, DK_MEMBLOCK_ALIGNMENT);
    if (s_f->nextra == DK_CMD_EXTRA_MAX) {
        LOGE("command memory: more than %u extra blocks in a frame\n", DK_CMD_EXTRA_MAX);
        abort();
    }
    m = cmd_block(size);
    s_extra_size[s_fi][s_f->nextra] = size;
    s_f->extra[s_f->nextra++] = m;
    s_st.cmd_extra++;
    dkCmdBufAddMemory(cb, m, 0, size);
}

/* The frame's command memory, once its fence passed: any overrun? */
static int s_slack_on = -1;      /* RECOMP_DK_GUARD=1: the slack read back (256 KB a frame) */
static void cmd_frame_check(uint32_t fi)
{
    Frame *f = &s_fr[fi];
    uint32_t i;
    if (s_slack_on < 0) {
        const char *e = getenv("RECOMP_DK_GUARD");
        s_slack_on = e && e[0] == '1';
    }
    if (!s_slack_on)
        return;
    cmd_slack_check(f->cmd_mem, DK_CMD_BYTES);
    for (i = 0; i < f->nextra; i++)
        cmd_slack_check(f->extra[i], s_extra_size[fi][i]);
}

static void targets_forget(void);

/* The state of a new command list: descriptor sets bound, caches dropped. */
static void list_begin(void)
{
    dkCmdBufClear(s_cb);
    dkCmdBufAddMemory(s_cb, s_f->cmd_mem, 0, DK_CMD_BYTES);
    dkCmdBufBarrier(s_cb, DkBarrier_None, DkInvalidateFlags_Descriptors | DkInvalidateFlags_Image
                                          | DkInvalidateFlags_Shader);
    dkCmdBufBindImageDescriptorSet(s_cb, s_f->desc_gpu, DK_MAX_DESC);
    dkCmdBufBindSamplerDescriptorSet(s_cb, dkMemBlockGetGpuAddr(s_samp_mem), DK_MAX_SAMPLERS);
    targets_forget();
}

static void gpu_check(const char *where);

/* ── Clocks ───────────────────────────────────────────────────────────
 *
 * sys-clk applies a profile per title and per mode; started from the
 * homebrew menu, the game runs under whatever title hosts it, and in
 * handheld mode with no profile at the console's own 1020 MHz CPU and
 * 307 MHz GPU (DK23: the GPU took 25 ms a frame at 1x). RECOMP_CLOCKS=1
 * (the menu's "Clocks") asks for CPU 1785 MHz, GPU 768 MHz (921.6 docked),
 * memory 1600 MHz, and asks again every 2 s: a dock or undock sets them
 * back. 0 leaves the clocks to the system and sys-clk. */
static int s_clk_mode = -1, s_clk_ok;
static ClkrstSession s_clk_cpu, s_clk_gpu, s_clk_emc;

static int clk_init(void)
{
    if (!s_clk_ok) {
        s_clk_ok = -1;
        if (R_SUCCEEDED(clkrstInitialize())
            && R_SUCCEEDED(clkrstOpenSession(&s_clk_cpu, PcvModuleId_CpuBus, 3))
            && R_SUCCEEDED(clkrstOpenSession(&s_clk_gpu, PcvModuleId_GPU, 3))
            && R_SUCCEEDED(clkrstOpenSession(&s_clk_emc, PcvModuleId_EMC, 3)))
            s_clk_ok = 1;
    }
    return s_clk_ok > 0;
}

void nv2a_dk_set_clocks(int on)
{
    s_clk_mode = on ? 1 : 0;
}

static void clocks_keep(void)
{
    static uint64_t next;
    uint64_t now;
    if (s_clk_mode < 0) {
        const char *e = getenv("RECOMP_CLOCKS");
        s_clk_mode = e && atoi(e) > 0;
    }
    if (s_clk_mode <= 0)
        return;
    now = ns_now();
    if (now < next)
        return;
    next = now + 2000000000ull;
    if (!clk_init())
        return;
    {
        int docked = appletGetOperationMode() == AppletOperationMode_Console;
        u32 want_c = 1785000000u, want_g = docked ? 921600000u : 768000000u, want_m = 1600000000u;
        u32 c = 0, g = 0, m = 0;
        static int told;
        Result rc = 0;
        clkrstGetClockRate(&s_clk_cpu, &c);
        clkrstGetClockRate(&s_clk_gpu, &g);
        clkrstGetClockRate(&s_clk_emc, &m);
        if (c < want_c) rc |= clkrstSetClockRate(&s_clk_cpu, want_c);
        if (g < want_g) rc |= clkrstSetClockRate(&s_clk_gpu, want_g);
        if (m < want_m) rc |= clkrstSetClockRate(&s_clk_emc, want_m);
        if (told++ < 3)
            LOGE("clocks: were CPU %u, GPU %u, memory %u MHz; asked %u/%u/%u (%s)\n", c / 1000000,
                 g / 1000000, m / 1000000, want_c / 1000000, want_g / 1000000, want_m / 1000000,
                 rc ? "refused" : "ok");
    }
}
/* GPU time per render target, summed between perf reports: the stretch from
 * one target's bind to the next (or to the present) goes to that target. */
#define DK_TT 48
static struct { uint32_t key, w, h; uint64_t ns, draws, binds; } s_tt[DK_TT];

static void tt_add(uint32_t key, uint32_t w, uint32_t h, uint64_t ns, uint32_t draws)
{
    int i, free_i = -1;
    for (i = 0; i < DK_TT; i++) {
        if (s_tt[i].binds && s_tt[i].key == key && s_tt[i].w == w && s_tt[i].h == h)
            break;
        if (!s_tt[i].binds && free_i < 0)
            free_i = i;
    }
    if (i == DK_TT) {
        if (free_i < 0)
            return;
        i = free_i;
        s_tt[i].key = key; s_tt[i].w = w; s_tt[i].h = h;
    }
    s_tt[i].ns += ns;
    s_tt[i].draws += draws;
    s_tt[i].binds++;
}

/* Dynamic resolution's fraction from a frame's GPU time (see big_scene). */
static double s_drs_min;                /* the lowest fraction; 0: off */
static double s_drs_k = 1.0;            /* the fraction drawn this frame */
static double s_drs_budget = 1000.0 / 30.0;
static uint64_t s_drs_sum, s_drs_n;     /* for the perf report: percent, frames */

static void drs_update(double gpu_ms)
{
    static double ema;
    static uint32_t n, hold;
    double k;
    s_drs_sum += (uint64_t)(s_drs_k * 100.0 + 0.5);
    s_drs_n++;
    if (s_drs_min <= 0.0) {
        s_drs_k = 1.0;
        return;
    }
    if (n++ % 120 == 0) {
        const char *e = getenv("RECOMP_VBLANK_HZ");      /* the menu's "Limite de FPS" sets it */
        s_drs_budget = e && atoi(e) > 61 ? 1000.0 / 60.0 : 1000.0 / 30.0;
    }
    ema = ema > 0.0 ? ema * 0.85 + gpu_ms * 0.15 : gpu_ms;
    if (hold) {
        hold--;
        return;
    }
    k = s_drs_k;
    if (ema > s_drs_budget * 0.90) {
        /* GPU time goes about with the pixels, k squared */
        k = s_drs_k * sqrt(s_drs_budget * 0.80 / ema);
        if (k > s_drs_k - 0.05)
            k = s_drs_k - 0.05;
    } else if (ema < s_drs_budget * 0.70) {
        k = s_drs_k + 0.05;
    }
    k = floor(k * 20.0 + 0.5) / 20.0;
    if (k < s_drs_min) k = s_drs_min;
    if (k > 1.0) k = 1.0;
    if (k != s_drs_k) {
        s_drs_k = k;
        hold = 20;
        ema = 0.0;
    }
}

static void frame_begin(void)
{
    s_f = &s_fr[s_fi];
    if (s_f->submitted) {
        /* A faulted GPU never signals: 2 s, then look. */
        while (dkFenceWait(&s_f->fence, 2000000000ll) == DkResult_Timeout)
            gpu_check("waiting for a frame");
        gpu_check("after a frame");
        s_f->submitted = 0;
    }
    if (s_f->ts_valid && s_f->ts_mem) {
        /* DkCounter_Timestamp reports {value, timestamp}: the second word */
        const volatile uint64_t *ts = (const volatile uint64_t *)dkMemBlockGetCpuAddr(s_f->ts_mem);
        uint64_t a = ts[1], b = ts[3], c = ts[5];
        if (c > a && c - a < 1000000000ull) {
            drs_update(dkTimestampToNs(c - a) / 1e6);
            s_st.gpu_ns += dkTimestampToNs(c - a);
            if (b >= a && b <= c)
                s_st.gpu_post_ns += dkTimestampToNs(c - b);
            s_st.gpu_frames++;
            if (b >= a && b <= c) {
                uint32_t k;
                uint64_t prev = a;
                for (k = 0; k < s_f->nts; k++) {
                    uint64_t t0 = ts[(3 + k) * 2 + 1];
                    uint64_t t1 = k + 1 < s_f->nts ? ts[(4 + k) * 2 + 1] : b;
                    if (k == 0 && t0 >= prev)
                        tt_add(0, 0, 0, dkTimestampToNs(t0 - prev), 0);   /* before any target */
                    if (t1 >= t0 && t1 <= c)
                        tt_add(s_f->ts_key[k], s_f->ts_w[k], s_f->ts_h[k], dkTimestampToNs(t1 - t0),
                               s_f->ts_draws[k]);
                }
            }
        }
        s_f->ts_valid = 0;
    }
    s_f->nts = 0;
    cmd_frame_check(s_fi);
    frame_release(s_f);
    s_f->ring_off = 0;
    s_ring_epoch++;
    s_f->ndesc = 0;
    list_begin();
    if (s_f->ts_mem)
        dkCmdBufReportCounter(s_cb, DkCounter_Timestamp, dkMemBlockGetGpuAddr(s_f->ts_mem));
}

/* The ring is CPU-cached (uncached memory faults on the unaligned stores
 * memcpy makes, and every store to it is slow): what the frame wrote goes
 * out to memory before the GPU reads it. */
static void ring_flush(void)
{
    if (s_f->ring_off)
        dkMemBlockFlushCpuCache(s_f->ring, 0, s_f->ring_off);
}

/* The ring or the descriptors ran out mid-frame: run what is recorded, wait
 * for it, and start the frame's memory over. */
/* ── GPU faults: what came before ─────────────────────────────────────
 *
 * A GPU fault puts the queue in an error state and deko3d's next call
 * aborts the process without a word (DK9 entering a race: dkQueueAcquireImage,
 * result 2359-0001). The renderer keeps the last events that are new to
 * the GPU (a surface, a texture, a cube, a program), checks the queue
 * before each submit and acquire, and on an error writes them out and ends.
 * RECOMP_DK_SYNC=1 also waits for the GPU after each draw that brought
 * something new, so that the fault is pinned to it. */
#define DK_EV 48
static char     s_ev[DK_EV][160];
static uint32_t s_nev, s_ev_pending;
static int      s_sync = -1;

static void ev_add(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void ev_add(const char *fmt, ...)
{
    va_list ap;
    int n = snprintf(s_ev[s_nev % DK_EV], sizeof s_ev[0], "f%u: ", s_frame);
    va_start(ap, fmt);
    vsnprintf(s_ev[s_nev % DK_EV] + n, sizeof s_ev[0] - (size_t)n, fmt, ap);
    va_end(ap);
    s_nev++;
    s_ev_pending = 1;
}

extern void switch_log_flush_now(void) __attribute__((weak));

static void gpu_check(const char *where)
{
    uint32_t i, from;
    if (!dkQueueIsInErrorState(s_queue))
        return;
    LOGE("GPU FAULT: the queue is in an error state (seen %s, frame %u); "
         "the last things new to the GPU, oldest first:\n", where, s_frame);
    from = s_nev > DK_EV ? s_nev - DK_EV : 0;
    for (i = from; i < s_nev; i++)
        LOGE("   %s\n", s_ev[i % DK_EV]);
    if (switch_log_flush_now)
        switch_log_flush_now();
    svcSleepThread(200000000ll);
    svcExitProcess();
}

static void submit_list(const char *where)
{
    DkCmdList list;
    gpu_check(where);
    ring_flush();
    list = dkCmdBufFinishList(s_cb);
    dkQueueSubmitCommands(s_queue, list);
}

static void flush_midframe(void)
{
    submit_list("before a mid-frame flush");
    dkQueueWaitIdle(s_queue);
    gpu_check("after a mid-frame flush");
    cmd_frame_check(s_fi);
    frame_release(s_f);
    s_f->ring_off = 0;
    s_ring_epoch++;
    s_f->ndesc = 0;
    s_st.flushes++;
    list_begin();
}

/* size bytes of the frame's ring, aligned; NULL when even a fresh ring
 * cannot hold them. Flushes when this frame's ring is full. */
static void *ring_alloc(uint32_t size, uint32_t align, DkGpuAddr *gpu)
{
    uint32_t at = align_up(s_f->ring_off, align);
    if (size > DK_RING_BYTES)
        return NULL;
    if (at + size > DK_RING_BYTES) {
        flush_midframe();
        at = 0;
    }
    s_f->ring_off = at + size;
    *gpu = s_f->ring_gpu + at;
    return s_f->ring_cpu + at;
}

/* ── Surfaces ─────────────────────────────────────────────────────── */

/* w, h: the surface in the title's pixels; pw, ph: the image (times the
 * render scale). As nv2a_vk.c. dw, dh: the part of the image drawn into,
 * pw x ph times the dynamic resolution's fraction when it was last drawn
 * (surf_dyn): what samplers and the present read. ms: the multisampled
 * image draws go to when MSAA is on, resolved into im before im is read
 * (surf_resolve; rgen: the gen resolved). */
typedef struct {
    uint32_t va, w, h, pw, ph;
    uint32_t vw, vw_frame;     /* drawn width (clip) of the frame: what is shown */
    DkImg    im;
    uint32_t used, gen;
    uint32_t aa_sx, aa_sy;
    uint32_t dw, dh, dyn_frame;
    int      zseen;            /* drawn with a depth buffer: a 3D scene */
    DkImg    ms;
    uint32_t ms_samples, rgen;
    /* drawn: the frame last drawn into; ghash: the guest's bytes under it
     * then (sampled), checked_at: when surf_stale last looked (DK51). */
    uint32_t drawn, ghash, checked_at;
} DkSurf;

typedef struct {
    uint32_t va, pw, ph, ms;
    DkImg    im;
    uint32_t used;
} DkDepthBuf;

/* 96, not 32 (DK51, 2026-12-17): each race adds render targets at new
 * addresses and the old ones stay; with 32 the oldest -- by last draw --
 * went first, and the neon under the car is a 64x64 target the title draws
 * once when the race loads and only samples after that. From the second or
 * third race it was gone, and its address read as a texture: whatever art
 * the guest had there (blue checks, signs, road paint), a new one each race.
 * Sampling now counts as use too (stage_image). */
#define DK_MAX_SURF 96
#define DK_MAX_DEPTH 16

static double   s_scale = 1.0;
static uint32_t s_max_size = 4096;
static DkSurf     s_surf[DK_MAX_SURF];
static DkDepthBuf s_depth[DK_MAX_DEPTH];
static DkSurf    *s_last;
static DkSurf    *s_rt;        /* bound render targets, NULL: none */
static DkDepthBuf *s_rt_depth;
static DkScissor  s_sc_cur;

static int s_ds_valid;
static int s_ms_cur = -1;      /* samples of the bound multisample state, -1: unknown */

/* ── Dynamic resolution and MSAA ──────────────────────────────────────
 *
 * Dynamic resolution (RECOMP_DK_DRS=<lowest fraction>, 0 off): the 3D
 * scene's surfaces (drawn with a depth buffer, 512x256 and up) keep their
 * images at the render scale, and each frame draws into a fraction k of
 * them, k from the GPU's own time (frame timestamps): over 90% of the
 * frame's budget (1/60 s with the vblank above 61 Hz, else 1/30) k goes
 * down, under 70% back up, in steps of 5%, held 20 frames after each
 * change. Nothing is made again, so a change costs nothing; the present
 * scales the drawn part up (FSR when chosen).
 *
 * MSAA (RECOMP_DK_MSAA=2|4): the same surfaces draw into a multisampled
 * image with its depth buffer, resolved into the plain one when that is
 * read (sampled, copied, presented). */
static int    s_msaa = -1;           /* samples: 1, 2, 4; -1 unread */
static int    s_msaa_next = -1;       /* the menu's, applied when it closes */

static void pic_init(void);

static int big_scene(const DkSurf *s)
{
    return s->zseen && s->w >= 512 && s->h >= 256;   /* not the effect buffers (SMALL_SCALE's) */
}

/* The fraction s draws into from now on, set the first time it is drawn in a
 * frame (sampling before that reads the last frame's dw, dh). */
static void surf_dyn(DkSurf *s)
{
    double k;
    if (s->dyn_frame == s_frame && s->dw)
        return;
    k = big_scene(s) ? s_drs_k : 1.0;
    s->dw = (uint32_t)(s->pw * k + 0.5);
    s->dh = (uint32_t)(s->ph * k + 0.5);
    if (s->dw < 1) s->dw = 1;
    if (s->dh < 1) s->dh = 1;
    if (s->dw > s->pw) s->dw = s->pw;
    if (s->dh > s->ph) s->dh = s->ph;
    s->dyn_frame = s_frame;
}

static void ms_bind(int samples)
{
    DkMultisampleState ms;
    if (samples == s_ms_cur)
        return;
    dkMultisampleStateDefaults(&ms);
    if (samples > 1) {
        ms.mode = ms.rasterizerMode = samples >= 4 ? DkMsMode_4x : DkMsMode_2x;
        dkMultisampleStateSetLocations(&ms, NULL, 0);   /* the hardware's standard pattern */
    }
    dkCmdBufBindMultisampleState(s_cb, &ms);
    s_ms_cur = samples;
}

/* A new command list: targets, scissor and fixed-function state are set
 * again before the next draw. */
static void targets_forget(void)
{
    s_rt = NULL;
    s_rt_depth = NULL;
    memset(&s_sc_cur, 0, sizeof s_sc_cur);
    s_ds_valid = 0;
    s_ms_cur = -1;
}

/* What MSAA drew into s, into s->im: before im is read. */
static void surf_resolve(DkSurf *s)
{
    if (!s || !s->ms.mem || s->rgen == s->gen)
        return;
    dkCmdBufBarrier(s_cb, DkBarrier_Fragments, 0);
    dkCmdBufResolveImage(s_cb, &s->ms.view, &s->im.view);
    dkCmdBufBarrier(s_cb, DkBarrier_Full, DkInvalidateFlags_Image);
    s->rgen = s->gen;
    s_rt = NULL;                 /* bound again before the next draw */
    s_rt_depth = NULL;
    s_ms_cur = -1;
}

static uint32_t to_stored(uint32_t v, uint32_t p, uint32_t l)
{
    return (uint32_t)(((uint64_t)v * p + l / 2) / l);
}

static void set_scissor(const DkScissor *sc)
{
    if (memcmp(sc, &s_sc_cur, sizeof *sc)) {
        dkCmdBufSetScissors(s_cb, 0, sc, 1);
        s_sc_cur = *sc;
    }
}

/* Depth buffers with the GPU's compression (fewer memory reads and writes per
 * depth test). RECOMP_DK_ZCOMP=0 makes them plain. */
static uint32_t dk_zcomp(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_DK_ZCOMP");
        on = !(e && e[0] == '0');
    }
    return on ? DkImageFlags_HwCompression : 0;
}

static void bind_targets(DkSurf *s, DkDepthBuf *d)
{
    DkViewport vp;
    DkScissor sc;
    if (s_rt == s && s_rt_depth == d)
        return;
    /* What was drawn before may be sampled after: finish it first. */
    dkCmdBufBarrier(s_cb, DkBarrier_Fragments, DkInvalidateFlags_Image);
    if (s_f && s_f->ts_mem && s_f->nts < DK_TS_TARGETS) {
        uint32_t k = s_f->nts++;
        dkCmdBufReportCounter(s_cb, DkCounter_Timestamp, dkMemBlockGetGpuAddr(s_f->ts_mem) + (3 + k) * 16);
        s_f->ts_key[k] = s->va | (d ? 1u : 0u);
        s_f->ts_w[k] = (uint16_t)s->pw;
        s_f->ts_h[k] = (uint16_t)s->ph;
        s_f->ts_draws[k] = 0;
    }
    dkCmdBufBindRenderTarget(s_cb, s->ms.mem ? &s->ms.view : &s->im.view, d ? &d->im.view : NULL);
    ms_bind(s->ms.mem ? (int)s->ms_samples : 1);
    if (!s->dw)
        surf_dyn(s);
    /* A negative height (to turn clip y over) made every draw vanish on the
     * console (DK2..DK4): the viewport stays positive, and clip y is turned
     * over in the shaders instead where needed (dk_flipy). The viewport is
     * the part drawn this frame (dynamic resolution). */
    vp.x = 0; vp.y = 0; vp.width = (float)s->dw; vp.height = (float)s->dh;
    vp.near = 0.0f; vp.far = 1.0f;
    dkCmdBufSetViewports(s_cb, 0, &vp, 1);
    sc.x = 0; sc.y = 0; sc.width = s->dw; sc.height = s->dh;
    dkCmdBufSetScissors(s_cb, 0, &sc, 1);
    s_sc_cur = sc;
    s_rt = s;
    s_rt_depth = d;
}

static void unbind_if(const DkSurf *s, const DkDepthBuf *d)
{
    if ((s && s_rt == s) || (d && s_rt_depth == d)) {
        s_rt = NULL;
        s_rt_depth = NULL;
    }
}

static uint32_t bytes_hash(uint32_t va, uint32_t bytes);



static uint32_t surf_guest_hash(const DkSurf *s)
{
    uint32_t bytes = s->w * s->h * 4;
    return bytes_hash(s->va, bytes > (4u << 20) ? (4u << 20) : bytes);
}

static DkSurf *surf_find(uint32_t va)
{
    int i;
    for (i = 0; i < DK_MAX_SURF; i++)
        if (s_surf[i].im.mem && s_surf[i].va == va)
            return &s_surf[i];
    return NULL;
}

static DkSurf *surf_get(uint32_t va, uint32_t w, uint32_t h, uint32_t aa_sx, uint32_t aa_sy)
{
    DkSurf *s = surf_find(va), *victim = NULL;
    int i;

    /* Grow, never shrink, as nv2a_gl.c / nv2a_vk.c. */
    if (s && s->w >= w && s->h >= h) {
        s->used = s_frame;
        if (s->drawn != s_frame) {
            s->drawn = s_frame;
            s->ghash = surf_guest_hash(s);
        }
        return s;
    }
    if (s) {
        if (s->w > w) w = s->w;
        if (s->h > h) h = s->h;
    }
    if (!s) {
        for (i = 0; i < DK_MAX_SURF; i++) {
            if (!s_surf[i].im.mem) { victim = &s_surf[i]; break; }
            if (!victim || s_surf[i].used < victim->used) victim = &s_surf[i];
        }
        s = victim;
    }
    if (s->im.mem) {
        unbind_if(s, NULL);
        if (s_last == s) s_last = NULL;
        garbage_add(s->im.mem);
        garbage_add(s->ms.mem);
    }
    memset(s, 0, sizeof *s);
    s->va = va; s->w = w; s->h = h; s->used = s_frame;
    s->aa_sx = aa_sx; s->aa_sy = aa_sy;
    {
        double k = s_scale, m = (double)(w > h ? w : h);
        /* RECOMP_GL_SMALL_SCALE=<k> (nv2a_gl.c's): off-screen targets
         * narrower than 512 -- the Remix's 384x240 speed-blur buffers, drawn
         * into ~30 times a frame, glow, shadow and reflection buffers -- at
         * scale k. At 1.5x the two blur buffers took 9.5 ms of GPU a frame
         * in a race (DK25 log, 2026-12-11), for a picture blurred anyway. */
        static double small = -1.0;
        if (small < 0.0) {
            const char *e = getenv("RECOMP_GL_SMALL_SCALE");
            small = e && atof(e) > 0.0 ? atof(e) : 0.0;
            if (small > 0.0)
                LOGE("targets narrower than 512 at %gx (RECOMP_GL_SMALL_SCALE)\n", small);
        }
        if (small > 0.0 && w < 512 && small < k)
            k = small;
        if (m * k > (double)s_max_size)
            k = (double)s_max_size / m;
        s->pw = (uint32_t)(w * k + 0.5); s->ph = (uint32_t)(h * k + 0.5);
        if (!s->pw) s->pw = 1;
        if (!s->ph) s->ph = 1;
    }
    if (!img_make(&s->im, s->pw, s->ph, 1, DkImageFormat_BGRA8_Unorm,
                  DkImageFlags_UsageRender | DkImageFlags_Usage2DEngine, 0)) {
        LOGE("surface 0x%08X %ux%u: image creation failed\n", va, w, h);
        memset(s, 0, sizeof *s);
        return NULL;
    }
    s->drawn = s_frame;
    s->ghash = surf_guest_hash(s);
    ev_add("surface %08X %ux%u (aa %ux%u) stored %ux%u", va, w, h, aa_sx, aa_sy, s->pw, s->ph);
    bind_targets(s, NULL);
    dkCmdBufClearColorFloat(s_cb, 0, DkColorMask_RGBA, 0.0f, 0.0f, 0.0f, 1.0f);
    if (s_trace)
        LOGE("surface 0x%08X %ux%u (aa %ux%u, stored %ux%u)\n", va, w, h, aa_sx, aa_sy, s->pw, s->ph);
    return s;
}

static DkDepthBuf *depth_get(uint32_t va, uint32_t pw, uint32_t ph, uint32_t ms, int *fresh)
{
    DkDepthBuf *d, *victim = NULL;
    int i;

    *fresh = 0;
    for (i = 0; i < DK_MAX_DEPTH; i++) {
        if (s_depth[i].im.mem && s_depth[i].va == va && s_depth[i].pw == pw && s_depth[i].ph == ph
            && s_depth[i].ms == ms) {
            s_depth[i].used = s_frame;
            return &s_depth[i];
        }
        if (!victim || (victim->im.mem && (!s_depth[i].im.mem || s_depth[i].used < victim->used)))
            victim = &s_depth[i];
    }
    d = victim;
    if (d->im.mem) {
        unbind_if(NULL, d);
        garbage_add(d->im.mem);
    }
    memset(d, 0, sizeof *d);
    d->va = va; d->pw = pw; d->ph = ph; d->ms = ms; d->used = s_frame;
    s_img_ms = ms >= 4 ? DkMsMode_4x : ms == 2 ? DkMsMode_2x : DkMsMode_1x;
    if (!img_make(&d->im, pw, ph, 1, DkImageFormat_Z24S8, DkImageFlags_UsageRender | dk_zcomp(), 0)) {
        LOGE("depth 0x%08X %ux%u: image creation failed\n", va, pw, ph);
        memset(d, 0, sizeof *d);
        return NULL;
    }
    *fresh = 1;
    ev_add("depth %08X %ux%u", va, pw, ph);
    if (s_trace)
        LOGE("depth 0x%08X %ux%u\n", va, pw, ph);
    return d;
}

/* The target of a draw or clear, as nv2a_vk.c's target(). A new depth
 * buffer is cleared to 1 here. */
static DkSurf *target(const Nv2aSurface *sf, uint32_t zeta_va, DkDepthBuf **dout)
{
    uint32_t bpp = sf->bytes_per_pixel ? sf->bytes_per_pixel : 4;
    uint32_t w = sf->pitch ? sf->pitch / bpp : sf->width;
    uint32_t h = sf->clip_y + sf->height;
    DkSurf *s;

    *dout = NULL;
    if (w < sf->clip_x + sf->width) w = sf->clip_x + sf->width;
    if (!w || !h || !sf->color_va || w > 4096 || h > 4096)
        return NULL;
    s = surf_get(sf->color_va, w, h, sf->aa_sx ? sf->aa_sx : 1, sf->aa_sy ? sf->aa_sy : 1);
    if (!s)
        return NULL;
    {
        uint32_t cw = sf->clip_x + sf->width < s->w ? sf->clip_x + sf->width : s->w;
        if (s->vw_frame != s_frame || cw > s->vw)
            s->vw = cw;
        s->vw_frame = s_frame;
    }
    if (zeta_va && !s->zseen) {
        /* A 3D scene: from now on dynamic resolution and MSAA apply to it. */
        s->zseen = 1;
        s->dyn_frame = 0;
        unbind_if(s, NULL);
    }
    if (s->zseen && big_scene(s)) {
        pic_init();
        if (s_msaa > 1 && !s->ms.mem) {
            s_img_ms = s_msaa >= 4 ? DkMsMode_4x : DkMsMode_2x;
            if (img_make(&s->ms, s->pw, s->ph, 1, DkImageFormat_BGRA8_Unorm,
                         DkImageFlags_UsageRender | DkImageFlags_HwCompression, 0)) {
                s->ms_samples = (uint32_t)s_msaa;
                s->rgen = s->gen;
                unbind_if(s, NULL);
                bind_targets(s, NULL);
                dkCmdBufClearColorFloat(s_cb, 0, DkColorMask_RGBA, 0.0f, 0.0f, 0.0f, 1.0f);
                ev_add("surface %08X: MSAA %ux", s->va, s->ms_samples);
            } else {
                memset(&s->ms, 0, sizeof s->ms);
            }
        }
    }
    if (s->dyn_frame != s_frame) {
        uint32_t ow = s->dw, oh = s->dh;
        surf_dyn(s);
        if (s->dw != ow || s->dh != oh)
            unbind_if(s, NULL);      /* the viewport changes */
    }
    if (zeta_va) {
        int fresh;
        DkDepthBuf *d = depth_get(zeta_va, s->pw, s->ph, s->ms.mem ? s->ms_samples : 1, &fresh);
        *dout = d;
        if (d && fresh) {
            bind_targets(s, d);
            dkCmdBufClearDepthStencil(s_cb, true, 1.0f, 0xFF, 0);
        }
    }
    s_last = s;
    return s;
}

/* ── Picture settings ─────────────────────────────────────────────────
 *
 * The OpenGL renderer's RECOMP_GL_* picture options, read once and changed
 * by the port's in-game menu (nv2a_dk_set_*): FSR 1.0 or bilinear scaling to
 * the screen, FXAA, sharpening, anisotropic filtering, and small UI art made
 * larger (RECOMP_GL_UI_SCALE). */
static struct {
    int   init, fsr, fxaa, aniso, ui;
    float sharp;
} s_pic;
static uint32_t s_tex_levels;            /* the texture tex_get is asked for: mip levels */

static void pic_init(void)
{
    const char *e;
    if (s_pic.init)
        return;
    s_pic.init = 1;
    e = getenv("RECOMP_GL_UPSCALE");
    s_pic.fsr = e && !strcmp(e, "fsr");
    e = getenv("RECOMP_GL_FXAA");
    s_pic.fxaa = !(e && e[0] == '0');
    e = getenv("RECOMP_GL_SHARPEN");
    s_pic.sharp = e ? (float)atof(e) : 0.5f;
    s_pic.sharp = s_pic.sharp < 0.0f ? 0.0f : s_pic.sharp > 1.0f ? 1.0f : s_pic.sharp;
    e = getenv("RECOMP_GL_ANISO");
    s_pic.aniso = e ? atoi(e) : 4;
    s_pic.aniso = s_pic.aniso < 1 ? 1 : s_pic.aniso > 16 ? 16 : s_pic.aniso;
    e = getenv("RECOMP_GL_UI_SCALE");
    s_pic.ui = e ? atoi(e) : 2;
    s_pic.ui = s_pic.ui < 1 ? 1 : s_pic.ui > 3 ? 3 : s_pic.ui;
    e = getenv("RECOMP_DK_MSAA");
    s_msaa = e ? atoi(e) : 1;
    s_msaa = s_msaa >= 4 ? 4 : s_msaa >= 2 ? 2 : 1;
    e = getenv("RECOMP_DK_DRS");
    s_drs_min = e ? atof(e) : 0.0;
    s_drs_min = s_drs_min <= 0.0 || s_drs_min >= 1.0 ? 0.0 : s_drs_min < 0.4 ? 0.4 : s_drs_min;
    LOGE("picture: %s, FXAA %s, sharpening %.1f, anisotropic %dx, UI art %dx, MSAA %dx, "
         "dynamic resolution %s%.0f%%\n",
         s_pic.fsr ? "FSR 1.0" : "bilinear", s_pic.fxaa ? "on" : "off", s_pic.sharp,
         s_pic.aniso, s_pic.ui, s_msaa, s_drs_min > 0.0 ? "down to " : "off ", s_drs_min * 100.0);
}

static int pic_aniso(void)
{
    pic_init();
    return s_pic.aniso;
}

/* Small single-level art (HUD dials, digits, menu pictures: 16..256 a side,
 * decoded to BGRA, not linear) is stored s_pic.ui times larger, made by
 * Catmull-Rom on premultiplied colour (nv2a_gl.c's tex_ui_scale, on the CPU
 * here, once per content). */
static uint32_t pic_ui_up(uint32_t color, uint32_t w, uint32_t h, uint32_t pitch,
                          uint32_t face, DkImageFormat fmt)
{
    (void)color;
    pic_init();
    if (s_pic.ui <= 1 || face || pitch || fmt != DkImageFormat_BGRA8_Unorm || s_tex_levels > 1
        || w < 16 || h < 16 || w > 256 || h > 256)
        return 1;
    return (uint32_t)s_pic.ui;
}

static inline void cr_weights(float t, float wt[4])
{
    float t2 = t * t, t3 = t2 * t;
    wt[0] = 0.5f * (-t3 + 2.0f * t2 - t);
    wt[1] = 0.5f * (3.0f * t3 - 5.0f * t2 + 2.0f);
    wt[2] = 0.5f * (-3.0f * t3 + 4.0f * t2 + t);
    wt[3] = 0.5f * (t3 - t2);
}

/* w x h BGRA up k times (2 or 3), clamped at the edges. Its own buffer. */
static uint32_t *ui_upscale(const uint32_t *src, uint32_t w, uint32_t h, uint32_t k)
{
    static float *pm, *mid;
    static uint32_t *out;
    static size_t cap_pm, cap_mid, cap_out;
    uint32_t W = w * k, H = h * k, x, y;
    int c;
    if ((size_t)w * h * 4 > cap_pm) { free(pm); cap_pm = (size_t)w * h * 4; pm = (float *)malloc(cap_pm * 4); }
    if ((size_t)W * h * 4 > cap_mid) { free(mid); cap_mid = (size_t)W * h * 4; mid = (float *)malloc(cap_mid * 4); }
    if ((size_t)W * H > cap_out) { free(out); cap_out = (size_t)W * H; out = (uint32_t *)malloc(cap_out * 4); }
    if (!pm || !mid || !out) {
        cap_pm = cap_mid = cap_out = 0;
        return NULL;
    }
    for (y = 0; y < w * h; y++) {               /* premultiplied */
        uint32_t p = src[y];
        float a = (float)(p >> 24) / 255.0f;
        pm[y * 4 + 0] = (float)(p & 0xFF) * a;
        pm[y * 4 + 1] = (float)((p >> 8) & 0xFF) * a;
        pm[y * 4 + 2] = (float)((p >> 16) & 0xFF) * a;
        pm[y * 4 + 3] = (float)(p >> 24);
    }
    for (x = 0; x < W; x++) {                    /* across */
        float sx = ((float)x + 0.5f) / (float)k - 0.5f, fx = floorf(sx), wt[4];
        int x0 = (int)fx;
        cr_weights(sx - fx, wt);
        for (y = 0; y < h; y++) {
            float acc[4] = { 0, 0, 0, 0 };
            int j;
            for (j = 0; j < 4; j++) {
                int xx = x0 - 1 + j;
                xx = xx < 0 ? 0 : xx >= (int)w ? (int)w - 1 : xx;
                for (c = 0; c < 4; c++)
                    acc[c] += wt[j] * pm[((size_t)y * w + (size_t)xx) * 4 + (size_t)c];
            }
            for (c = 0; c < 4; c++)
                mid[((size_t)y * W + x) * 4 + (size_t)c] = acc[c];
        }
    }
    for (y = 0; y < H; y++) {                    /* down */
        float sy = ((float)y + 0.5f) / (float)k - 0.5f, fy = floorf(sy), wt[4];
        int y0 = (int)fy, j;
        cr_weights(sy - fy, wt);
        for (x = 0; x < W; x++) {
            float acc[4] = { 0, 0, 0, 0 }, a;
            uint32_t r, g, b, aa;
            for (j = 0; j < 4; j++) {
                int yy = y0 - 1 + j;
                yy = yy < 0 ? 0 : yy >= (int)h ? (int)h - 1 : yy;
                for (c = 0; c < 4; c++)
                    acc[c] += wt[j] * mid[((size_t)yy * W + x) * 4 + (size_t)c];
            }
            a = acc[3] < 0.0f ? 0.0f : acc[3] > 255.0f ? 255.0f : acc[3];
            for (c = 0; c < 3; c++) {
                float v = a > 0.5f ? acc[c] * 255.0f / a : 0.0f;
                acc[c] = v < 0.0f ? 0.0f : v > 255.0f ? 255.0f : v;
            }
            r = (uint32_t)(acc[0] + 0.5f); g = (uint32_t)(acc[1] + 0.5f);
            b = (uint32_t)(acc[2] + 0.5f); aa = (uint32_t)(a + 0.5f);
            out[(size_t)y * W + x] = r | g << 8 | b << 16 | aa << 24;
        }
    }
    return out;
}

/* ── Textures ─────────────────────────────────────────────────────── */

typedef struct {
    uint32_t va, color, w, h, pitch, hash, bytes;
    uint32_t face;              /* cube map: bytes per face; 0 = 2D */
    DkImg    im;
    DkImageFormat fmt;
    uint32_t used, checked;
    uint32_t up;                /* stored this many times larger (pic_ui_up) */
    uint32_t levels;            /* mip levels uploaded (1: the top one only) */
    uint32_t rewrites;          /* content changes at this address (tex_get) */
    uint32_t changed_at;        /* the frame of the last one */
    uint32_t hash_full;         /* hash is bytes_hash_full's, not the sampled one */
    /* tex_scrub: every byte hashed as uploaded (palette too), the bytes and
     * palette it covers, and stale: changed since, upload again. */
    uint32_t scrub, chain, pal_va, stale;
    uint32_t pal_hash;          /* P8: the palette's bytes as uploaded */
    /* The HD pack (hd_pack.c): each content looked up once (hd_checked =
     * the hash looked up), a replacement asked for (hd_pending, hd_key) and,
     * once the worker has it, its own image, drawn while the content is the
     * one it replaces (hd_hash). */
    uint32_t hd_seen, hd_checked, hd_pending, hd_hash, hd_bytes;
    uint64_t hd_key;
    DkImg    hd;
} DkTex;

#define DK_MAX_TEX 1024
#define TEX_BUCKETS 2048
static DkTex    s_tex[DK_MAX_TEX];
static uint16_t s_tex_head[TEX_BUCKETS], s_tex_next[DK_MAX_TEX];
static uint64_t s_tex_bytes;
static uint32_t *s_decode;
static size_t    s_decode_cap;
static uint32_t s_palette_reg, s_palette_va;
static DkImg    s_dummy, s_dummy_cube;   /* transparent black, for empty stages */

static uint32_t tex_bucket(uint32_t va, uint32_t color, uint32_t w, uint32_t h)
{
    uint32_t k = va ^ (color << 24) ^ (w << 12) ^ (h << 4);
    k ^= k >> 15; k *= 0x2C1B3C6Du; k ^= k >> 12;
    return k & (TEX_BUCKETS - 1);
}
static void tex_index_add(DkTex *t)
{
    uint32_t b = tex_bucket(t->va, t->color, t->w, t->h);
    uint16_t i = (uint16_t)(t - s_tex);
    s_tex_next[i] = s_tex_head[b];
    s_tex_head[b] = (uint16_t)(i + 1);
}
static void tex_index_del(DkTex *t)
{
    uint16_t *at = &s_tex_head[tex_bucket(t->va, t->color, t->w, t->h)];
    uint16_t i = (uint16_t)(t - s_tex);
    while (*at) {
        if (*at == i + 1) { *at = s_tex_next[i]; return; }
        at = &s_tex_next[*at - 1];
    }
}

/* 1: swizzled (power-of-two size in the format), 0: linear. */
static int tex_size_from_format(uint32_t color)
{
    if (color >= 0x0C && color <= 0x0F)
        return 1;
    switch (color) {
    case 0x10: case 0x11: case 0x12: case 0x13: case 0x14: case 0x15:
    case 0x16: case 0x17: case 0x18: case 0x1B: case 0x1C: case 0x1D:
    case 0x1E: case 0x1F: case 0x20: case 0x24: case 0x25: case 0x26:
    case 0x2E: case 0x2F: case 0x30: case 0x31: case 0x34: case 0x35:
    case 0x36: case 0x37: case 0x40: case 0x41: case 0x43: case 0x44:
    case 0x45: case 0x46:
        return 0;
    default:
        return 1;
    }
}

static uint32_t bytes_hash(uint32_t va, uint32_t bytes)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset() + va;
    uint32_t h = 2166136261u ^ bytes, step, i;
    if (!bytes)
        return h;
    step = bytes / 256;
    if (step < 4) step = 4;
    step &= ~3u;
    for (i = 0; i + 4 <= bytes; i += step) {
        uint32_t w;
        memcpy(&w, mem + i, 4);
        h = (h ^ w) * 16777619u;
    }
    memcpy(&i, mem + bytes - 4, 4);
    return (h ^ i) * 16777619u;
}

/* Every byte, for images the CPU rewrites in place (movies, UI): see
 * nv2a_vk.c. */
static uint32_t bytes_hash_full(uint32_t va, uint32_t bytes)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset() + va;
    uint64_t h0 = 1469598103934665603ull ^ bytes, h1 = 0x9E3779B97F4A7C15ull;
    uint32_t i;

    s_st.hashed += bytes;
    for (i = 0; i + 16 <= bytes; i += 16) {
        uint64_t a, b;
        memcpy(&a, mem + i, 8);
        memcpy(&b, mem + i + 8, 8);
        h0 = (h0 ^ a) * 1099511628211ull;
        h1 = (h1 ^ b) * 0xBF58476D1CE4E5B9ull;
    }
    for (; i < bytes; i++)
        h0 = (h0 ^ mem[i]) * 1099511628211ull;
    h0 ^= h1 * 31u;
    return (uint32_t)(h0 ^ (h0 >> 32));
}

/* An image's bytes in guest memory. 8- and 16-bit formats were counted at 4
 * bytes a texel until DK41 (2026-12-13): the change checks of a 256x256 P8
 * image hashed 192 KB of whatever follows it, saw it "rewritten" every
 * frame (11 000 times in a session) and uploaded it again -- most of the
 * race's ~2 uploads a frame. */
static uint32_t tex_bytes(uint32_t color, uint32_t w, uint32_t h, uint32_t pitch)
{
    if (color == 0x0C) return ((w + 3) / 4) * ((h + 3) / 4) * 8;
    if (color == 0x0E || color == 0x0F) return ((w + 3) / 4) * ((h + 3) / 4) * 16;
    if (pitch) return pitch * h;
    switch (color) {
    case 0x00: case 0x01: case 0x0B: case 0x19:
        return w * h;
    case 0x02: case 0x03: case 0x04: case 0x05:
    case 0x1A: case 0x27: case 0x28: case 0x29:
        return w * h * 2;
    default:
        return w * h * 4;
    }
}

/* Bytes per texel of the swizzled formats whose mip chain is uploaded
 * (those the decoder reads: nv2a_pb_exec.c's linear_twin, and I8); 0 for
 * the rest, which keep their top level only. */
static uint32_t tex_mip_bpp(uint32_t color)
{
    switch (color) {
    case 0x00: case 0x0B: case 0x19:             return 1;
    case 0x02: case 0x03: case 0x04: case 0x05:  return 2;
    case 0x06: case 0x07:                        return 4;
    default:                                     return 0;
    }
}

/* One mip level's bytes in guest memory (DXT: whole 4x4 blocks). */
static uint32_t tex_level_bytes(uint32_t color, uint32_t w, uint32_t h)
{
    if (color == 0x0C || color == 0x0E || color == 0x0F)
        return tex_bytes(color, w, h, 0);
    return w * h * tex_mip_bpp(color);
}

/* The levels a 2D swizzled texture is made with: what the format says,
 * down to 1x1 at most. RECOMP_DK_MIPS=0 keeps the top level only. */
static uint32_t tex_mip_levels(uint32_t color, uint32_t w, uint32_t h, uint32_t asked)
{
    static int on = -1;
    uint32_t most = 1, m = w > h ? w : h;
    if (on < 0) {
        const char *e = getenv("RECOMP_DK_MIPS");
        on = !(e && e[0] == '0');
    }
    if (!on || asked <= 1)
        return 1;
    if (color == 0x0C || color == 0x0E || color == 0x0F) {
        /* DXT: whole 4x4 blocks only, the smaller levels are left out */
        uint32_t s = w < h ? w : h;
        if (s < 4)
            return 1;
        for (most = 1; s > 4; s >>= 1)
            most++;
        return asked < most ? asked : most;
    }
    if (!tex_mip_bpp(color))
        return 1;
    while (m > 1) { m >>= 1; most++; }
    return asked < most ? asked : most;
}

static uint32_t swizzle_index(uint32_t u, uint32_t v, uint32_t w, uint32_t h)
{
    uint32_t out = 0, bit = 0, mw = w - 1, mh = h - 1, m;
    for (m = 1; mw >= m || mh >= m; m <<= 1) {
        if (mw >= m) { if (u & m) out |= 1u << bit; bit++; }
        if (mh >= m) { if (v & m) out |= 1u << bit; bit++; }
    }
    return out;
}

static int decode_indexed(uint32_t va, uint32_t w, uint32_t h, uint32_t *out)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    uint32_t entries = 256u >> ((s_palette_reg >> 2) & 3);
    const uint8_t *idx = mem + va;
    uint32_t x, y;
    if (!(s_palette_reg & ~0x3Fu))
        return 0;
    for (y = 0; y < h; y++)
        for (x = 0; x < w; x++) {
            uint32_t i = idx[swizzle_index(x, y, w, h)], c;
            if (i >= entries) i = 0;
            memcpy(&c, mem + s_palette_va + i * 4, 4);
            out[y * w + x] = c;
        }
    return 1;
}

static void tex_free(DkTex *t)
{
    garbage_add(t->im.mem);
    garbage_add(t->hd.mem);
    s_tex_bytes -= t->bytes;
    tex_index_del(t);
    memset(t, 0, sizeof *t);
}

static void tex_account(DkTex *t, uint32_t bytes)
{
    static uint64_t budget;
    s_st.texs++;
    s_st.tex_bytes += bytes;
    if (!budget) {
        const char *e = getenv("RECOMP_GL_TEX_MB");
        budget = (uint64_t)(e && atoi(e) > 0 ? atoi(e) : 256) << 20;
    }
    s_tex_bytes += (uint64_t)bytes - t->bytes;
    t->bytes = bytes;
    while (s_tex_bytes > budget) {
        DkTex *lru = NULL;
        uint32_t i;
        for (i = 0; i < DK_MAX_TEX; i++) {
            DkTex *c = &s_tex[i];
            if (c->im.mem && c != t && c->used != s_frame && (!lru || c->used < lru->used))
                lru = c;
        }
        if (!lru)
            break;
        tex_free(lru);
    }
}

/* Copy `bytes` at `src` (tight rows) into mip level `level` (w x h) of
 * layer `layer` of the image, through the ring. The caller puts the
 * barriers around (tex_fill). */
static void tex_upload(DkTex *t, const void *src, uint32_t bytes, uint32_t layer,
                       uint32_t level, uint32_t w, uint32_t h)
{
    DkGpuAddr ga;
    void *dst = ring_alloc(bytes, 256, &ga);
    DkCopyBuf cb;
    DkImageRect rc;
    DkImageView v;

    if (!dst)
        return;
    memcpy(dst, src, bytes);
    memset(&cb, 0, sizeof cb);
    cb.addr = ga;
    rc.x = 0; rc.y = 0; rc.z = 0;
    rc.width = w; rc.height = h; rc.depth = 1;
    v = t->im.view;
    if (t->face) {
        v.type = DkImageType_2DArray;
        v.layerOffset = (uint16_t)layer;
        v.layerCount = 1;
    }
    if (t->levels > 1) {
        v.mipLevelOffset = (uint8_t)level;
        v.mipLevelCount = 1;
    }
    dkCmdBufCopyBufferToImage(s_cb, &cb, &v, &rc, 0);
}

/* Cube map faces follow each other, each with its mip chain, padded to 128
 * bytes; +X -X +Y -Y +Z -Z (nv2a_vk.c). */
static uint32_t cube_face_bytes(uint32_t color, uint32_t w, uint32_t h, uint32_t levels)
{
    uint32_t n = 0, l;
    if (!levels)
        levels = 1;
    for (l = 0; l < levels; l++) {
        n += tex_bytes(color, w, h, 0);
        w = w > 1 ? w / 2 : 1;
        h = h > 1 ? h / 2 : 1;
    }
    return (n + 127) & ~127u;
}

/* Level `level` (w x h, at va) of layer `layer`. */
static void tex_fill_level(DkTex *t, uint32_t va, uint32_t layer, uint32_t level,
                           uint32_t w, uint32_t h)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    uint32_t color = t->color, pitch = t->pitch;
    Nv2aTexture nt;

    if (t->fmt != DkImageFormat_BGRA8_Unorm) {              /* DXT as it is */
        tex_upload(t, mem + va, tex_bytes(color, w, h, 0), layer, level, w, h);
        return;
    }
    if (color == 0x12 && pitch && !(pitch & 3) && pitch / 4 >= w) {
        /* Linear A8R8G8B8 (movie frames, the race's loading picture): the
         * bytes are B8G8R8A8 already. The rows go packed: a row pitch handed
         * to the copy engine faulted the GPU (DK10, 720x480 at pitch 3072). */
        DkGpuAddr ga;
        uint8_t *dst = (uint8_t *)ring_alloc(w * h * 4, 256, &ga), *p;
        uint32_t y;
        DkCopyBuf cb;
        DkImageRect rc;
        if (!dst)
            return;
        for (y = 0, p = dst; y < h; y++, p += w * 4)
            memcpy(p, mem + va + (size_t)y * pitch, w * 4);
        memset(&cb, 0, sizeof cb);
        cb.addr = ga;
        rc.x = 0; rc.y = 0; rc.z = 0;
        rc.width = w; rc.height = h; rc.depth = 1;
        dkCmdBufCopyBufferToImage(s_cb, &cb, &t->im.view, &rc, 0);
        (void)layer;
        return;
    }
    if ((size_t)w * h > s_decode_cap) {
        free(s_decode);
        s_decode_cap = (size_t)w * h;
        s_decode = (uint32_t *)malloc(s_decode_cap * 4);
    }
    if (!s_decode)
        return;
    if (color == 0x06 || color == 0x07) {
        const uint32_t *src = (const uint32_t *)(mem + va);
        uint32_t x, y, fill = color == 0x07 ? 0xFF000000u : 0;
        for (y = 0; y < h; y++)
            for (x = 0; x < w; x++)
                s_decode[(size_t)y * w + x] = src[swizzle_index(x, y, w, h)] | fill;
    } else {
        int ok;
        memset(&nt, 0, sizeof nt);
        nt.offset = va; nt.width = w; nt.height = h; nt.pitch = pitch; nt.color = color;
        nt.addr_u = nt.addr_v = 1;
        ok = color == 0x0B ? decode_indexed(va, w, h, s_decode)
                           : nv2a_backend_decode_texture(&nt, s_decode);
        if (!ok) {
            uint32_t k;
            for (k = 0; k < w * h; k++)
                s_decode[k] = 0xFFFF00FFu;
            if (s_trace)
                LOGE("texture 0x%08X format 0x%02X not decodable\n", va, color);
        }
    }
    if (t->up > 1 && level == 0) {
        uint32_t *big = ui_upscale(s_decode, w, h, t->up);
        if (big) {
            tex_upload(t, big, w * h * t->up * t->up * 4, layer, 0, w * t->up, h * t->up);
            return;
        }
    }
    tex_upload(t, s_decode, w * h * 4, layer, level, w, h);
}

/* Every level of layer `layer`, one barrier before (draws may still sample
 * the old contents) and one after. */
static void tex_fill(DkTex *t, uint32_t va, uint32_t layer)
{
    uint32_t l, w = t->w, h = t->h, n = t->levels > 1 ? t->levels : 1;
    dkCmdBufBarrier(s_cb, DkBarrier_Full, 0);
    for (l = 0; l < n; l++) {
        tex_fill_level(t, va, layer, l, w, h);
        va += tex_level_bytes(t->color, w, h);
        w = w > 1 ? w / 2 : 1;
        h = h > 1 ? h / 2 : 1;
    }
    dkCmdBufBarrier(s_cb, DkBarrier_Full, DkInvalidateFlags_Image);
}

/* ── The HD pack ──────────────────────────────────────────────────────
 *
 * Replacement textures from <game>/../hd/textures/<hash>.png, and with
 * RECOMP_GL_TEX_DUMP=1 every texture written to hd/dump/ to make them
 * (tools/hd_upscale.sh): nv2a_gl's hd_pack.c, the same names, so a pack
 * made under either renderer serves both. Its worker decodes, mipmaps and
 * DXT-compresses; hd_drain uploads a few a frame. The original is drawn
 * until then, and again whenever the title rewrites the content. */

/* nv2a_gl.c's tex_full_hash: level 0's bytes, format, size, palette. */
static uint64_t tex_full_hash(const DkTex *t)
{
    const uint8_t *p = (const uint8_t *)xbox_GetMemoryOffset() + t->va;
    uint64_t h = 1469598103934665603ull;
    uint32_t n, i;
    switch (t->color) {
    case 0x00: case 0x01: case 0x0B: case 0x19:
        n = t->w * t->h; break;
    case 0x02: case 0x03: case 0x04: case 0x05:
    case 0x1A: case 0x27: case 0x28: case 0x29:
        n = t->w * t->h * 2; break;
    default:
        n = tex_bytes(t->color, t->w, t->h, 0); break;
    }
    for (i = 0; i < n; i++)
        h = (h ^ p[i]) * 1099511628211ull;
    h = (h ^ t->color) * 1099511628211ull;
    h = (h ^ ((uint64_t)t->w << 16 | t->h)) * 1099511628211ull;
    if (t->color == 0x0B && s_palette_va) {
        const uint8_t *pal = (const uint8_t *)xbox_GetMemoryOffset() + s_palette_va;
        for (i = 0; i < 1024; i++)
            h = (h ^ pal[i]) * 1099511628211ull;
    }
    return h;
}

static uint32_t s_hd_up, s_hd_asked;          /* for the log */

static void tex_hd(DkTex *t)
{
    uint64_t key;
    t->hd_seen = 1;
    t->hd_pending = 0;                        /* the content changed: an older request is moot */
    t->hd_checked = t->hash;
    key = tex_full_hash(t);
    if (hd_pack_dumping()) {
        if ((size_t)t->w * t->h > s_decode_cap) {
            free(s_decode);
            s_decode_cap = (size_t)t->w * t->h;
            s_decode = (uint32_t *)malloc(s_decode_cap * 4);
        }
        if (s_decode) {
            Nv2aTexture nt;
            int ok;
            memset(&nt, 0, sizeof nt);
            nt.offset = t->va; nt.width = t->w; nt.height = t->h; nt.color = t->color;
            nt.addr_u = nt.addr_v = 1;
            ok = t->color == 0x0B ? decode_indexed(t->va, t->w, t->h, s_decode)
                                  : nv2a_backend_decode_texture(&nt, s_decode);
            if (ok)
                hd_pack_dump(key, s_decode, (int)t->w, (int)t->h);
        }
    }
    if (hd_pack_has(key)) {
        t->hd_key = key;
        t->hd_pending = 1;
        s_hd_asked++;
        hd_pack_request(key);
    }
}

/* What a draw samples: the replacement while it stands for this content. */
static const DkImageView *tex_done(DkTex *t)
{
    /* Not for an image rewritten while shown: a replacement would lag it, and
     * looking each content up hashes every byte. */
    if (!t->pitch && !t->face && t->rewrites <= 4 && (!t->hd_seen || t->hd_checked != t->hash)
        && hd_pack_init())
        tex_hd(t);
    return t->hd.mem && t->hd_hash == t->hash ? &t->hd.view : &t->im.view;
}

/* Once a frame: the replacements the worker finished, into every texture
 * waiting for that content -- a few a frame, so no upload is a hitch. */
static void hd_drain(void)
{
    int n, i;
    for (n = 0; n < 4; n++) {
        HdTex *h = hd_pack_poll();
        int l, levels;
        if (!h)
            break;
        /* whole 4x4 blocks only (tex_mip_levels) */
        for (levels = 0; levels < h->levels && h->lw[levels] >= 4 && h->lh[levels] >= 4; levels++) { }
        for (i = 0; i < DK_MAX_TEX && levels > 0; i++) {
            DkTex *t = &s_tex[i];
            uint32_t bytes = 0;
            if (!t->im.mem || !t->hd_pending || t->hd_key != h->key || t->hd_checked != t->hash)
                continue;
            if (t->hd.mem)
                garbage_add(t->hd.mem);
            memset(&t->hd, 0, sizeof t->hd);
            s_img_levels = (uint32_t)levels;
            if (!img_make(&t->hd, (uint32_t)h->w, (uint32_t)h->h, 1,
                          h->alpha ? DkImageFormat_RGBA_BC3 : DkImageFormat_RGBA_BC1, 0, 0)) {
                memset(&t->hd, 0, sizeof t->hd);
                t->hd_pending = 0;
                continue;
            }
            dkCmdBufBarrier(s_cb, DkBarrier_Fragments, 0);
            for (l = 0; l < levels; l++) {
                DkGpuAddr ga;
                void *dst = ring_alloc(h->bytes[l], 256, &ga);
                DkCopyBuf cb;
                DkImageRect rc = { 0, 0, 0, (uint32_t)h->lw[l], (uint32_t)h->lh[l], 1 };
                DkImageView v = t->hd.view;
                if (!dst)
                    break;
                memcpy(dst, h->data[l], h->bytes[l]);
                memset(&cb, 0, sizeof cb);
                cb.addr = ga;
                v.mipLevelOffset = (uint8_t)l;
                v.mipLevelCount = 1;
                dkCmdBufCopyBufferToImage(s_cb, &cb, &v, &rc, 0);
                bytes += h->bytes[l];
            }
            dkCmdBufBarrier(s_cb, DkBarrier_Fragments, DkInvalidateFlags_Image);
            t->hd_hash = t->hash;
            t->hd_pending = 0;
            tex_account(t, t->bytes - t->hd_bytes + bytes);
            t->hd_bytes = bytes;
            s_hd_up++;
        }
        hd_pack_tex_free(h);
    }
}

/* The fast checks look at 256 words of an image, every fourth frame: an
 * image first seen while the title was still writing it, whose sampled
 * words were already final, stays half old for good -- the neon under the
 * car (white bars, a grid of dots) and the HUD gone after a race until
 * the car moved (DK37-39, 2026-12-13). In the background, a few cached
 * images a frame are hashed in full against their upload and made again
 * when they differ: any image is checked every second or two. */
static uint32_t s_scrub_at;
static void tex_scrub(void)
{
    uint32_t budget = 192u << 10, n;
    for (n = 0; n < DK_MAX_TEX && budget; n++) {
        DkTex *t = &s_tex[s_scrub_at];
        uint32_t h;
        s_scrub_at = (s_scrub_at + 1) % DK_MAX_TEX;
        if (!t->im.mem || t->stale || !t->chain || t->chain > (4u << 20)
            || s_frame - t->changed_at < 60)            /* hot: checked in full already */
            continue;
        budget = t->chain >= budget ? 0 : budget - t->chain;
        h = bytes_hash_full(t->va, t->chain)
          ^ (t->color == 0x0B ? bytes_hash(t->pal_va, 1024) * 31u : 0u);
        if (h == t->scrub)
            continue;
        t->stale = 1;
        s_st.scrub_stale++;
        {
            static int told;
            if (told++ < 40)
                LOGE("[texcheck] stale %08X format %02X %ux%u pitch %u: changed after its upload (%u frames ago), uploading again\n",
                     t->va, t->color, t->w, t->h, t->pitch, s_frame - t->changed_at);
        }
    }
}

/* RECOMP_DK_TEXFAST (in-game menu, live): 1, the default, the fast change
 * checks below (sampled, every fourth frame); 0 every image hashed in full
 * -- at every use up to 64 KB, once a frame above. DK45 made full the
 * default for the neon under the car: ~22 MB hashed a frame, 8-9 ms, and
 * the neon unchanged -- it was the fixed-function texgen and lighting
 * (gl_vsh.c, DK46), not a stale texture. RECOMP_DK_TEXCHECK, the key
 * before, is no longer read. */
static int s_texcheck = -1;
void nv2a_dk_set_texcheck(int fast) { s_texcheck = fast != 0; }

/* face: bytes per cube face (cube_face_bytes), 0 for a 2D texture. */
static const DkImageView *tex_get(uint32_t va, uint32_t color, uint32_t w, uint32_t h,
                                  uint32_t pitch, uint32_t face)
{
    DkTex *t = NULL, *victim = NULL;
    uint32_t i, hash;
    DkImageFormat fmt = DkImageFormat_BGRA8_Unorm;
    uint32_t layers = face ? 6 : 1, f, size, up, levels = 1, chain, rewrites;
    int hot, full, would_skip;
    uint32_t pal_hash = 0;
    const DkImageView *dummy = face ? &s_dummy_cube.view : &s_dummy.view;

    if (!face && !pitch && tex_size_from_format(color))
        levels = tex_mip_levels(color, w, h, s_tex_levels);
    chain = tex_bytes(color, w, h, pitch);
    if (levels > 1) {
        uint32_t l, lw = w, lh = h;
        for (chain = 0, l = 0; l < levels; l++) {
            chain += tex_level_bytes(color, lw, lh);
            lw = lw > 1 ? lw / 2 : 1;
            lh = lh > 1 ? lh / 2 : 1;
        }
    }

    /* P8: one cached image per palette. The title draws the same indices
     * with more than one palette (the neon under the car), and an image
     * kept by address alone showed the last palette uploaded for up to four
     * frames -- right only while something else kept re-uploading it (DK41,
     * 2026-12-13). The palette is 1 KB: hashed at every use. */
    if (color == 0x0B)
        pal_hash = bytes_hash(s_palette_va, 1024);
    for (i = s_tex_head[tex_bucket(va, color, w, h)]; i; i = s_tex_next[i - 1]) {
        DkTex *c = &s_tex[i - 1];
        if (c->im.mem && c->va == va && c->color == color && c->w == w && c->h == h
            && c->face == face
            && (color != 0x0B || (c->pal_va == s_palette_va && c->pal_hash == pal_hash))) {
            t = c;
            break;
        }
    }
    /* A texture the title has just rewritten (hot: changed within the last
     * second) is checked at every use and in full, as nv2a_gl.c does: the
     * sampled hash looks at 256 words, so an image caught half written (a
     * menu title streamed in over a few frames, text drawn into a swizzled
     * texture between draws) matched its final samples and stayed half old
     * -- the map screen's title letters filled with pieces of other art
     * (DK31, 2026-12-11). Only while hot: the city streams new art into the
     * slots of old art all the time, and keeping every slot that ever
     * changed on full checks took "textures" to ~10 ms a frame (DK32).
     *
     * The rest are sampled, and only every fourth frame: the 256 words are a
     * cache miss each, over the few hundred textures of a race frame most of
     * the renderer's ~5 ms of "textures" (DK31). A change is then seen a few
     * frames late, and the texture is hot from then on. */
    hot = t && t->rewrites && s_frame - t->changed_at < 60;
    /* Hot and larger than 64 KB: once a frame, not at every use. Text drawn
     * between draws lives in small images; a few big ones the title
     * rewrites every frame (~5 a frame, ~170 KB each, in parts of a race)
     * hashed in full at each of their draws cost 5-10 ms a frame (DK33). */
    if (s_texcheck < 0) {
        const char *e = getenv("RECOMP_DK_TEXFAST");
        s_texcheck = !(e && e[0] == '0');
    }
    if (!s_texcheck && t && !t->stale && t->hash_full && t->checked == s_frame
        && chain > 65536 && !face) {
        t->used = s_frame;                   /* big: hashed in full once a frame */
        return tex_done(t);
    }
    would_skip = t && !t->stale && s_frame - t->checked < (!hot ? 4u : chain > 65536 ? 1u : 0u);
    if (s_texcheck && would_skip) {
        t->used = s_frame;
        return tex_done(t);
    }
    /* Small images (up to 32 KB: the neon's glow, decals, menu art) are
     * hashed in full: the title rewrites some of them in place when a race
     * or a car loads -- the neon's colour -- and the 256 sampled words missed
     * the change, so the old image stayed on the GPU until something made
     * the texture again (DK54: the neon was right only after a menu option
     * re-created every texture, 2026-12-17). */
    full = !s_texcheck || (!face && !tex_size_from_format(color)) || hot || chain <= 32768;
    hash = full ? bytes_hash_full(va, face ? face * 6 : chain) : bytes_hash(va, face ? face * 6 : chain);
    if (color == 0x0B)
        hash ^= bytes_hash(s_palette_va, 1024) * 31u;
    if (!s_texcheck && t && !t->stale && !t->hash_full)
        t->stale = 1;                        /* kept by a sampled hash: made again */
    if (s_texcheck && t && !t->stale && t->hash_full != (uint32_t)full) {
        /* Cooled down: the full hash it has was checked a moment ago, so the
         * sampled one starts from here. */
        t->hash = hash;
        t->hash_full = full;
        t->used = t->checked = s_frame;
        return tex_done(t);
    }
    if (t && !t->stale && t->hash == hash) {
        t->used = t->checked = s_frame;
        return tex_done(t);
    }
    if (would_skip) {
        /* RECOMP_DK_TEXCHECK=0: a change the fast checks would have missed
         * (DK39: the neon under the car is right only with full checks). */
        static uint32_t told_va[64];
        static int ntold;
        int k, seen = 0;
        for (k = 0; k < ntold; k++)
            seen |= told_va[k] == va;
        if (!seen && ntold < 64) {
            told_va[ntold++] = va;
            LOGE("[texcheck] fast checks miss %08X format %02X %ux%u pitch %u levels %u: %s, checked %u frames ago, rewrites %u, palette %08X, %u bytes\n",
                 va, color, w, h, pitch, levels, hot ? "hot" : "cold", s_frame - t->checked, t->rewrites,
                 color == 0x0B ? s_palette_va : 0, chain);
        }
    }
    rewrites = t ? t->rewrites + 1 : 0;      /* same image, new content */
    if (rewrites == 60) {
        /* Rewritten over and over: which images, for the perf work (DK35:
         * ~3 re-uploads a frame, 4-7 ms of "textures"). */
        static int told;
        DkSurf *near = NULL;
        for (i = 0; i < DK_MAX_SURF; i++)
            if (s_surf[i].im.mem && va >= s_surf[i].va
                && va < s_surf[i].va + s_surf[i].h * s_surf[i].w * 4)
                near = &s_surf[i];
        if (told++ < 24)
            LOGE("[perf] texture %08X format %02X %ux%u pitch %u face %u levels %u: rewritten 60 times%s\n",
                 va, color, w, h, pitch, face, levels, near ? " (inside a render target)" : "");
    }
    if (rewrites && !full) {                 /* hot from now on: checked in full */
        hash = bytes_hash_full(va, face ? face * 6 : chain);
        if (color == 0x0B)
            hash ^= bytes_hash(s_palette_va, 1024) * 31u;
        full = 1;
    }
    /* DXT images under 64 texels a side go decoded, BGRA8 (2026-12-17):
     * the GPU's copy of such a BCn image came back wrong from its second
     * 64-byte block column on, again after every upload ([texverify],
     * RECOMP_DK_TEXVERIFY=1): every 64x32 and 32x32 image with a mip chain,
     * and a 256x32 one without. 64x64 and up came back right. That was the
     * neon under the car (its glow in a wrong colour, in dots or bars), the
     * tyre marks (yellow, blue or red stripes) and the garage's HUD, deko3d
     * only, changing with whatever art the broken part showed. */
    if (!(w < 64 || h < 64)) {
        if (color == 0x0C) fmt = DkImageFormat_RGBA_BC1;
        if (color == 0x0E) fmt = DkImageFormat_RGBA_BC2;
        if (color == 0x0F) fmt = DkImageFormat_RGBA_BC3;
    }
    /* Rewritten in place more than a few times: text or a gauge drawn into
     * the image while it is shown. The 2x copy would lag it: kept as drawn. */
    up = rewrites > 4 ? 1 : pic_ui_up(color, w, h, pitch, face, fmt);
    if (t && (t->fmt != fmt || t->pitch != pitch || t->up != up || t->levels != levels)) {
        tex_free(t);
        t = NULL;
    }
    if (!t) {
        for (i = 0; i < DK_MAX_TEX; i++) {
            DkTex *c = &s_tex[i];
            if (!c->im.mem) { if (!victim || victim->im.mem) victim = c; }
            else if (!victim || (victim->im.mem && c->used < victim->used)) victim = c;
        }
        t = victim;
        if (t->im.mem)
            tex_free(t);
        t->va = va; t->color = color; t->w = w; t->h = h; t->pitch = pitch; t->fmt = fmt;
        t->face = face;
        t->up = up;
        t->levels = levels;
        s_img_levels = levels;
        if (levels > 1)
            s_st.mip_texs++;
        if (!img_make(&t->im, w * up, h * up, layers, fmt, 0, 0)) {
            memset(t, 0, sizeof *t);
            return dummy;
        }
        tex_index_add(t);
        {
            /* Only shapes not seen before: a race loads hundreds of textures. */
            static uint32_t seen[256];
            static uint32_t nseen;
            uint32_t k = color | ((uint32_t)__builtin_ctz(w | 0x10000) << 8)
                       | ((uint32_t)__builtin_ctz(h | 0x10000) << 13) | (layers << 18)
                       | ((pitch != 0) << 22), j;
            for (j = 0; j < nseen && seen[j] != k; j++) { }
            if (j == nseen && nseen < 256) {
                seen[nseen++] = k;
                ev_add("texture %08X format %02X %ux%u pitch %u layers %u face %u", va, color, w, h,
                       pitch, layers, face);
            }
        }
        if (s_trace)
            LOGE("texture 0x%08X format 0x%02X %ux%u pitch %u%s\n", va, color, w, h, pitch,
                 face ? " cube" : "");
    }
    t->hash = hash;
    t->hash_full = full;
    t->stale = 0;
    t->chain = face ? face * 6 : chain;
    t->pal_va = color == 0x0B ? s_palette_va : 0;
    t->pal_hash = pal_hash;
    t->scrub = full ? hash : bytes_hash_full(va, t->chain)
             ^ (color == 0x0B ? bytes_hash(s_palette_va, 1024) * 31u : 0u);
    t->rewrites = rewrites;
    t->changed_at = s_frame;
    t->used = t->checked = s_frame;
    for (f = 0; f < layers; f++)
        tex_fill(t, va + f * face, f);
    size = fmt != DkImageFormat_BGRA8_Unorm ? chain : w * h * 4 * up * up;
    if (levels > 1 && fmt == DkImageFormat_BGRA8_Unorm)
        size = size / 3 * 4;            /* the chain: a third more */
    tex_account(t, size * layers);
    return tex_done(t);
}

/* A cube map whose faces the title renders (race car reflections: six
 * targets, one per face, every frame), assembled from the surfaces by the
 * 2D engine whenever a face was drawn into since the last copy. */
typedef struct {
    uint32_t va, w, h, face, size;
    DkImg    im;
    DkSurf  *src[6];
    uint32_t gen[6];
    uint32_t used;
} DkCube;
#define DK_MAX_CUBE 4
static DkCube s_cube[DK_MAX_CUBE];

static const DkImageView *cube_from_surfaces(uint32_t va, uint32_t w, uint32_t h, uint32_t face,
                                             DkSurf *faces[6])
{
    DkCube *c = NULL;
    uint32_t f, size = 0;
    int i, copied = 0;

    for (f = 0; f < 6; f++)
        if (faces[f] && to_stored(w, faces[f]->pw, faces[f]->w) > size)
            size = to_stored(w, faces[f]->pw, faces[f]->w);
    if (!size)
        return &s_dummy_cube.view;
    for (i = 0; i < DK_MAX_CUBE; i++)
        if (s_cube[i].im.mem && s_cube[i].va == va && s_cube[i].w == w && s_cube[i].h == h
            && s_cube[i].face == face && s_cube[i].size == size) {
            c = &s_cube[i];
            break;
        }
    if (!c) {
        for (i = 0; i < DK_MAX_CUBE; i++)
            if (!c || !s_cube[i].im.mem || (c->im.mem && s_cube[i].used < c->used))
                c = &s_cube[i];
        if (c->im.mem)
            garbage_add(c->im.mem);
        memset(c, 0, sizeof *c);
        if (!img_make(&c->im, size, size, 6, DkImageFormat_BGRA8_Unorm,
                      DkImageFlags_Usage2DEngine, DkMemBlockFlags_ZeroFillInit)) {
            memset(c, 0, sizeof *c);
            return &s_dummy_cube.view;
        }
        c->va = va; c->w = w; c->h = h; c->face = face; c->size = size;
        ev_add("cube %08X %ux%u face %u stored %u", va, w, h, face, size);
        if (s_trace)
            LOGE("cube 0x%08X %ux%u from surfaces (stored %u)\n", va, w, h, size);
    }
    c->used = s_frame;
    for (f = 0; f < 6; f++) {
        DkSurf *sf = faces[f];
        DkImageRect src, dst;
        DkImageView v;
        if (!sf || (c->src[f] == sf && c->gen[f] == sf->gen))
            continue;
        surf_resolve(sf);
        if (!copied) {
            dkCmdBufBarrier(s_cb, DkBarrier_Fragments, 0);
            copied = 1;
        }
        src.x = 0; src.y = 0; src.z = 0;
        src.width = to_stored(w, sf->dw ? sf->dw : sf->pw, sf->w);
        src.height = to_stored(h, sf->dh ? sf->dh : sf->ph, sf->h);
        src.depth = 1;
        /* Never past the surface: a blit reading outside its image faults. */
        if (src.width > sf->pw || src.height > sf->ph) {
            static int told;
            if (!told++)
                ev_add("cube %08X face %u: source %ux%u past surface %08X %ux%u, clamped", va, f,
                   src.width, src.height, sf->va, sf->pw, sf->ph);
            if (src.width > sf->pw) src.width = sf->pw;
            if (src.height > sf->ph) src.height = sf->ph;
        }
        dst.x = 0; dst.y = 0; dst.z = 0;
        dst.width = size; dst.height = size; dst.depth = 1;
        v = c->im.view;
        v.type = DkImageType_2DArray;
        v.layerOffset = (uint16_t)f;
        v.layerCount = 1;
        dkCmdBufBlitImage(s_cb, &sf->im.view, &src, &v, &dst, DkBlitFlag_FilterLinear, 0);
        c->src[f] = sf;
        c->gen[f] = sf->gen;
    }
    if (copied)
        dkCmdBufBarrier(s_cb, DkBarrier_Fragments, DkInvalidateFlags_Image);
    return &c->im.view;
}

/* Samplers: wrap u, wrap v, mag, min (nv2a_vk.c's key). */
static DkWrapMode wrap_mode(uint32_t m)
{
    switch (m) {
    case 2:  return DkWrapMode_MirroredRepeat;
    case 3:  return DkWrapMode_ClampToEdge;
    case 4:  return DkWrapMode_ClampToBorder;
    case 5:  return DkWrapMode_ClampToEdge;
    default: return DkWrapMode_Repeat;
    }
}

static uint32_t sampler_get(uint32_t key)
{
    DkSampler smp;
    int i;
    for (i = 0; i < s_nsamp; i++)
        if (s_samp_key[i] == key)
            return (uint32_t)i;
    if (s_nsamp == DK_MAX_SAMPLERS)
        return 0;                           /* never in practice: 4 x 4 x 4 keys */
    dkSamplerDefaults(&smp);
    smp.wrapMode[0] = wrap_mode(key & 0xF);
    smp.wrapMode[1] = wrap_mode((key >> 8) & 0xF);
    smp.wrapMode[2] = DkWrapMode_Repeat;
    smp.magFilter = (key & 0x10000) ? DkFilter_Nearest : DkFilter_Linear;
    smp.minFilter = (key & 0x20000) ? DkFilter_Nearest : DkFilter_Linear;
    smp.mipFilter = (key & 0x80000) ? DkMipFilter_Linear
                  : (key & 0x40000) ? DkMipFilter_Nearest : DkMipFilter_None;
    if (smp.minFilter == DkFilter_Linear && pic_aniso() > 1 && !(key & 0x100000))
        smp.maxAnisotropy = (float)pic_aniso();
    dkSamplerDescriptorInitialize((DkSamplerDescriptor *)(s_samp_cpu + (size_t)s_nsamp * DK_DESC_SIZE), &smp);
    s_samp_key[s_nsamp] = key;
    return (uint32_t)s_nsamp++;
}

/* An image descriptor in the frame's set, for this draw. Made once per view
 * and list: a descriptor per stage per draw (four, most of them the empty
 * stages' dummy) cost 15-20 ms a frame in a race (DK12). The cache starts
 * over with each command list (ndesc back to 0) and whenever an image is
 * made (the same view address may then hold another image). */
#define DESC_CACHE 1024
static const DkImageView *s_dc_key[DESC_CACHE];
static uint16_t s_dc_val[DESC_CACHE];
static uint32_t s_dc_gen = ~0u, s_dc_epoch = ~0u, s_dc_list;

static uint32_t desc_add(const DkImageView *v)
{
    uint32_t h, idx;
    if (s_f->ndesc == DK_MAX_DESC)
        flush_midframe();
    if (s_f->ndesc == 0)
        s_dc_list++;                     /* a fresh set: nothing in it is ours yet */
    if (s_dc_gen != s_img_gen || s_dc_epoch != s_dc_list) {
        memset(s_dc_key, 0, sizeof s_dc_key);
        s_dc_gen = s_img_gen;
        s_dc_epoch = s_dc_list;
    }
    h = (uint32_t)(((uintptr_t)v >> 4) * 2654435761u) & (DESC_CACHE - 1);
    while (s_dc_key[h]) {
        if (s_dc_key[h] == v)
            return s_dc_val[h];
        h = (h + 1) & (DESC_CACHE - 1);
    }
    idx = s_f->ndesc++;
    dkImageDescriptorInitialize((DkImageDescriptor *)(s_f->desc_cpu + (size_t)idx * DK_DESC_SIZE),
                                v, false, false);
    if (s_f->ndesc < DESC_CACHE * 3 / 4) {   /* keep the table from filling */
        s_dc_key[h] = v;
        s_dc_val[h] = (uint16_t)idx;
    }
    return idx;
}

static void rt_scale(uint32_t w, uint32_t h, uint32_t sw, uint32_t sh,
                     uint32_t aa_sx, uint32_t aa_sy, float scale[2])
{
    uint32_t lw = sw / (aa_sx ? aa_sx : 1), lh = sh / (aa_sy ? aa_sy : 1);
    if (w < lw) scale[0] *= (float)w / (float)lw;
    if (h < lh) scale[1] *= (float)h / (float)lh;
}

/* ── The speed blur's strength ────────────────────────────────────────
 *
 * MC3 blurs at speed by blending copies of the frame back over it: a draw
 * that samples one of its own render surfaces (not the one it draws into)
 * and blends it with SRC_ALPHA/INV_SRC_ALPHA, SRC_ALPHA/ONE (the streaks
 * from street lights) or DST_ALPHA/ONE. Those draws are weakened by the
 * fragment shader's u_odim (gl_psh.c) -- RECOMP_DK_BLUR: 0 none, 1 low,
 * 2 medium, 3 high, 4 as the game draws it. mc3port's motion_blur and
 * light_streaks settings find the same draws (src/pc/renderer_game.cpp). */
static int s_blur_lvl = -1;

static uint32_t s_blur_seen;             /* the kinds logged once */

/* This draw's dimming of colour and alpha, 0 for most draws. */
static void blur_dim(const uint32_t *r, const Nv2aRawBatch *b, const DkSurf *target,
                     uint32_t blend, uint32_t bsrc, uint32_t bdst, float dim[2])
{
    static const float keep[4] = { 0.0f, 0.3f, 0.6f, 0.85f };
    const DkSurf *src;
    int kind;
    dim[0] = dim[1] = 0.0f;
    if (s_blur_lvl < 0) {
        const char *e = getenv("RECOMP_DK_BLUR");
        s_blur_lvl = e && e[0] >= '0' && e[0] <= '4' ? e[0] - '0' : 2;
        LOGE("speed blur: level %d of 0..3%s\n", s_blur_lvl, s_blur_lvl == 4 ? " (as the game draws it)" : "");
    }
    if (s_blur_lvl >= 4 || !blend || !(r[(0x1B00 + 0x0C) / 4] & 0x40000000u) || !b->tex_va[0])
        return;
    if (bsrc == 0x302 && bdst == 0x303)      kind = 0;   /* the blur, mixed in */
    else if (bsrc == 0x302 && bdst == 1)     kind = 1;   /* the streaks, added */
    else if (bsrc == 0x304 && bdst == 1)     kind = 2;   /* the blur buffer, added */
    else return;
    src = surf_find(b->tex_va[0]);
    if (!src || src == target)
        return;
    if (!(s_blur_seen & (1u << kind))) {
        s_blur_seen |= 1u << kind;
        LOGE("speed blur: a %s pass (%ux%u from %08X into %ux%u), level %d\n",
             kind == 0 ? "mixed" : kind == 1 ? "streak" : "added", src->w, src->h,
             b->tex_va[0], target->w, target->h, s_blur_lvl);
    }
    if (kind == 0)
        dim[1] = 1.0f - keep[s_blur_lvl];                 /* less alpha: less of the copy */
    else
        dim[0] = dim[1] = 1.0f - keep[s_blur_lvl];        /* less of what is added */
}

/* Stage i's image, sampler key and texcoord scale (nv2a_vk.c's
 * bind_stage). Records uploads. */
static void stage_image(const uint32_t *regs, int i, float scale[2], const DkImageView **view,
                        uint32_t *skey)
{
    int cube = ((regs[0x1E70 / 4] >> (5 * i)) & 0x1F) == 3;
    uint32_t base = (0x1B00u + (uint32_t)i * 0x40u) / 4;
    uint32_t control0 = regs[base + 3];
    uint32_t format = regs[base + 1];
    uint32_t color = (format >> 8) & 0xFF;
    uint32_t va, w, h, pitch = 0, addr, filter;
    DkSurf *rt;

    scale[0] = scale[1] = 1.0f;
    *view = cube ? &s_dummy_cube.view : &s_dummy.view;
    *skey = 0;
    if (!(control0 & 0x40000000u) || !regs[base])
        return;
    va = s_batch->tex_va[i];
    if (tex_size_from_format(color)) {
        w = 1u << ((format >> 20) & 0xF);
        h = 1u << ((format >> 24) & 0xF);
    } else {
        uint32_t rect = regs[base + 7];
        w = rect >> 16;
        h = rect & 0xFFFF;
        pitch = regs[base + 4] >> 16;
        if (w) scale[0] = 1.0f / (float)w;
        if (h) scale[1] = 1.0f / (float)h;
    }
    if (!w || !h || w > 4096 || h > 4096)
        return;
    s_palette_reg = regs[base + 8];
    s_palette_va = s_batch->pal_va[i];
    rt = cube ? NULL : surf_find(va);
    if (rt && s_frame - rt->drawn > 120 && s_frame - rt->checked_at >= 30) {
        /* Not drawn into for two seconds: has the title put something else
         * in its memory (a texture loaded where an old race's target was)?
         * The guest's bytes under a target only change when the CPU writes
         * them, so a change means the target is gone. */
        rt->checked_at = s_frame;
        if (surf_guest_hash(rt) != rt->ghash) {
            static int told;
            if (told++ < 20)
                LOGE("[surf] %08X %ux%u: its memory was rewritten %u frames after the last draw: read as a texture now\n",
                     rt->va, rt->w, rt->h, s_frame - rt->drawn);
            unbind_if(rt, NULL);
            if (s_last == rt) s_last = NULL;
            garbage_add(rt->im.mem);
            garbage_add(rt->ms.mem);
            memset(rt, 0, sizeof *rt);
            rt = NULL;
        }
    }
    if (rt)
        rt->used = s_frame;                 /* sampled: still in use (DK51) */
    if (cube) {
        if (format & 4) {               /* CUBEMAP_ENABLE; mip levels in [19:16] */
            uint32_t face = cube_face_bytes(color, w, h, (format >> 16) & 0xF), f;
            DkSurf *faces[6];
            int any = 0;
            for (f = 0; f < 6; f++)
                any |= (faces[f] = surf_find(va + f * face)) != NULL;
            *view = any ? cube_from_surfaces(va, w, h, face, faces)
                        : tex_get(va, color, w, h, 0, face);
        }
    } else if (rt) {
        surf_resolve(rt);
        *view = &rt->im.view;
        rt_scale(w, h, rt->w, rt->h, rt->aa_sx, rt->aa_sy, scale);
        if (rt->dw && rt->dw < rt->pw) scale[0] *= (float)rt->dw / (float)rt->pw;   /* dynamic resolution */
        if (rt->dh && rt->dh < rt->ph) scale[1] *= (float)rt->dh / (float)rt->ph;
    } else {
        s_tex_levels = (format >> 16) & 0xF;     /* for pic_ui_up */
        *view = tex_get(va, color, w, h, pitch, 0);
    }
    addr = regs[base + 2];
    filter = regs[base + 5];
    *skey = (addr & 0xF0F);
    if (((filter >> 24) & 0xF) == 1) *skey |= 0x10000;
    {
        /* MIN: 1 nearest, 2 linear, 3/4 nearest/linear with the nearest
         * level, 5/6 with the two nearest levels blended */
        uint32_t m = (filter >> 16) & 0xFF;
        if (m == 1 || m == 3 || m == 5) *skey |= 0x20000;
        if (m == 3 || m == 4) *skey |= 0x40000;
        if (m == 5 || m == 6) *skey |= 0x80000;
    }
    if (rt)
        *skey |= 0x100000;   /* render targets: screen-space reads, no anisotropy (one level) */
}

/* ── Shader pack ──────────────────────────────────────────────────── */

typedef struct {
    uint32_t magic, header_sz, control_sz, code_sz, programs_off, num_programs;
} DkshHeader;

typedef struct {
    uint64_t key;
    uint32_t stage;
    DkShader shader;
} PackEnt;

static PackEnt   *s_pack;
static uint32_t   s_npack;
static DkMemBlock s_code_mem;

static const char *sd_path(const char *name, char *out, size_t cap)
{
    snprintf(out, cap, "sdmc:/switch/" XBOXRECOMP_APP_NAME "/%s", name);
    return out;
}

static int pack_cmp(const void *a, const void *b)
{
    const PackEnt *x = (const PackEnt *)a, *y = (const PackEnt *)b;
    if (x->key != y->key) return x->key < y->key ? -1 : 1;
    return (int)x->stage - (int)y->stage;
}

/* dkshaders.bin (tools/dkpack.sh): every shader into one code block,
 * initialised now. */
static void pack_load(void)
{
    char path[256];
    FILE *f = fopen(sd_path("dkshaders.bin", path, sizeof path), "rb");
    uint8_t *buf, *p, *end;
    long n;
    uint32_t code = 0, at = 0, i = 0;

    if (!f) {
        LOGE("no %s: no program can be drawn (make dkpack, then stage it)\n", path);
        return;
    }
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    buf = (uint8_t *)malloc((size_t)n);
    if (!buf || fread(buf, 1, (size_t)n, f) != (size_t)n) {
        fclose(f);
        free(buf);
        LOGE("%s: read failed\n", path);
        return;
    }
    fclose(f);
    end = buf + n;
    /* Pass 1: count and size the code. */
    for (p = buf; p + 24 <= end; ) {
        uint32_t sz;
        const DkshHeader *h;
        memcpy(&sz, p + 16, 4);
        h = (const DkshHeader *)(p + 24);
        if (*(const uint32_t *)p != DK_PACK_MAGIC || p + 24 + sz > end)
            break;
        code += align_up(h->code_sz, DK_SHADER_CODE_ALIGNMENT);
        s_npack++;
        p += 24 + align_up(sz, 8);
    }
    s_pack = (PackEnt *)calloc(s_npack ? s_npack : 1, sizeof *s_pack);
    s_code_mem = block_make(code ? code : DK_SHADER_CODE_ALIGNMENT,
                            DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached | DkMemBlockFlags_Code);
    if (!s_pack || !s_code_mem) {
        LOGE("shader pack: out of memory\n");
        s_npack = 0;
        free(buf);
        return;
    }
    for (p = buf; p + 24 <= end && i < s_npack; i++) {
        uint32_t sz, stage;
        uint64_t key;
        const DkshHeader *h = (const DkshHeader *)(p + 24);
        DkShaderMaker sm;
        memcpy(&stage, p + 4, 4);
        memcpy(&key, p + 8, 8);
        memcpy(&sz, p + 16, 4);
        memcpy((uint8_t *)dkMemBlockGetCpuAddr(s_code_mem) + at, p + 24 + h->control_sz, h->code_sz);
        sm.codeMem = s_code_mem;
        sm.control = h;                         /* read during dkShaderInitialize */
        sm.codeOffset = at;
        sm.programId = 0;
        dkShaderInitialize(&s_pack[i].shader, &sm);
        s_pack[i].key = key;
        s_pack[i].stage = stage;
        at += align_up(h->code_sz, DK_SHADER_CODE_ALIGNMENT);
        p += 24 + align_up(sz, 8);
    }
    free(buf);
    qsort(s_pack, s_npack, sizeof *s_pack, pack_cmp);
    LOGE("shader pack: %u shaders, %u KB of code\n", s_npack, code / 1024);
}

/* Clip y turned over in the vertex shaders (nv2a_dk_glsl.h), with the
 * winding turned over to match. RECOMP_DK_FLIPY=0/1 overrides the build's
 * default (DK_FLIPY_DEFAULT). The pack holds both forms. */
#ifndef DK_FLIPY_DEFAULT
#define DK_FLIPY_DEFAULT 0
#endif
static int dk_flipy(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_DK_FLIPY");
        on = e && (e[0] == '0' || e[0] == '1') ? e[0] == '1' : DK_FLIPY_DEFAULT;
        LOGE("clip y %s\n", on ? "turned over in the shaders" : "as generated");
    }
    return on;
}

static const DkShader *pack_find(const char *glsl, uint32_t stage)
{
    char *t = nv2a_dk_glsl(glsl, stage == DK_STAGE_VERT && dk_flipy());
    PackEnt k, *e;
    if (!t)
        return NULL;
    k.key = nv2a_dk_key(t, stage);
    k.stage = stage;
    free(t);
    e = (PackEnt *)bsearch(&k, s_pack, s_npack, sizeof *s_pack, pack_cmp);
    return e ? &e->shader : NULL;
}

/* ── Programs ─────────────────────────────────────────────────────── */

typedef struct {
    uint64_t   vkey;
    Nv2aPshKey pkey;
    const DkShader *vs, *fs;   /* both NULL: not in the pack */
    int        next;
    int        live;
} DkProg;

#define DK_MAX_PROG 4096
#define PROG_BUCKETS 2048
static DkProg   s_prog[DK_MAX_PROG];
static int      s_prog_head[PROG_BUCKETS];
static uint32_t s_nprog, s_prog_missing;

#define PROG_REC_MAGIC 0x4350564Eu              /* nv2a_gl.c's ProgRec */
typedef struct {
    uint32_t   magic, xform, vp_start, slots;
    Nv2aPshKey pk;
    uint32_t   prog[136][4];
} ProgRec;

static uint64_t prog_hash(const Nv2aRawBatch *b)
{
    uint64_t h = 1469598103934665603ull;
    uint32_t pc, k;
    for (pc = b->vp_start; pc < b->vp_slots; pc++) {
        for (k = 0; k < 4; k++)
            h = (h ^ b->vp_program[pc][k]) * 1099511628211ull;
        if (b->vp_program[pc][3] & 1)
            break;
    }
    return h ? h : 1;
}

static uint32_t prog_bucket(uint64_t vkey, const Nv2aPshKey *pk)
{
    const uint32_t *w = (const uint32_t *)pk;
    uint64_t h = vkey ^ 1469598103934665603ull;
    size_t i;
    for (i = 0; i < sizeof *pk / 4; i++)
        h = (h ^ w[i]) * 1099511628211ull;
    return (uint32_t)(h ^ (h >> 32)) & (PROG_BUCKETS - 1);
}

/* A program the pack lacks: recorded for the next pack. */
static void prog_rec_append(const Nv2aRawBatch *b, const Nv2aPshKey *pk)
{
    char path[256];
    ProgRec rec;
    FILE *f;
    memset(&rec, 0, sizeof rec);
    rec.magic = PROG_REC_MAGIC;
    rec.xform = b->xform == 2 ? 2 : 1;
    rec.pk = *pk;
    if (rec.xform == 2 && b->vp_program && b->vp_slots <= 136) {
        rec.vp_start = b->vp_start;
        rec.slots = b->vp_slots;
        memcpy(rec.prog, b->vp_program, (size_t)b->vp_slots * 16);
    }
    if ((f = fopen(sd_path("progcache.bin", path, sizeof path), "ab"))) {
        fwrite(&rec, sizeof rec, 1, f);
        fclose(f);
    }
}

static const DkProg *prog_get(const Nv2aRawBatch *b, const Nv2aPshKey *pk)
{
    static uint32_t last_gen;
    static uint64_t last_vkey;
    static const DkProg *last;
    static char vsrc[320 * 1024], fsrc[64 * 1024];
    uint64_t vkey = 0;
    uint32_t bucket;
    DkProg *p;
    int i;
    size_t n;

    if (b->xform == 2) {
        if (b->vp_prog_gen != last_gen || !last_vkey) {
            last_vkey = prog_hash(b);
            last_gen = b->vp_prog_gen;
        }
        vkey = last_vkey;
    }
    if (last && last->vkey == vkey && !memcmp(&last->pkey, pk, sizeof *pk))
        return last;
    bucket = prog_bucket(vkey, pk);
    for (i = s_prog_head[bucket]; i; i = s_prog[i - 1].next) {
        DkProg *c = &s_prog[i - 1];
        if (c->vkey == vkey && !memcmp(&c->pkey, pk, sizeof *pk))
            return last = c;
    }
    if (s_nprog == DK_MAX_PROG) {
        /* Full: forget them all (the shaders stay in the pack). */
        memset(s_prog_head, 0, sizeof s_prog_head);
        s_nprog = 0;
    }
    p = &s_prog[s_nprog++];
    memset(p, 0, sizeof *p);
    p->vkey = vkey;
    p->pkey = *pk;
    p->next = s_prog_head[bucket];
    s_prog_head[bucket] = (int)(p - s_prog) + 1;
    last = p;

    n = (size_t)snprintf(vsrc, sizeof vsrc, "%s", nv2a_gl_vsh_prelude());
    if (vkey) {
        int k = nv2a_gl_vsh_program(b->vp_program, b->vp_slots, b->vp_start, vsrc + n, sizeof vsrc - n);
        if (k < 0)
            return p;
        n += (size_t)k;
        snprintf(vsrc + n, sizeof vsrc - n, "%s", nv2a_gl_vsh_main_program());
    } else {
        snprintf(vsrc + n, sizeof vsrc - n, "%s", nv2a_gl_vsh_fixed());
    }
    if (nv2a_gl_psh(pk, fsrc, sizeof fsrc) < 0)
        return p;
    p->vs = pack_find(vsrc, DK_STAGE_VERT);
    p->fs = pack_find(fsrc, DK_STAGE_FRAG);
    if (!p->vs || !p->fs) {
        p->vs = p->fs = NULL;
        s_prog_missing++;
        prog_rec_append(b, pk);
        if (s_trace || s_prog_missing <= 20)
            LOGE("program not in the pack (%s%s missing; xform %u): its draws are skipped\n",
                 pack_find(vsrc, DK_STAGE_VERT) ? "" : "vertex ",
                 pack_find(fsrc, DK_STAGE_FRAG) ? "" : "fragment", b->xform);
    } else {
        ev_add("program %u (xform %u, vertex key %016llX)", s_nprog, b->xform,
               (unsigned long long)vkey);
    }
    return p;
}

/* ── Render state ─────────────────────────────────────────────────── */

static float byte_f(uint32_t v, int shift) { return (float)((v >> shift) & 0xFF) / 255.0f; }
static void argb_vec4(uint32_t v, float out[4])
{
    out[0] = byte_f(v, 16); out[1] = byte_f(v, 8);
    out[2] = byte_f(v, 0);  out[3] = byte_f(v, 24);
}

static uint32_t zmax_of(const uint32_t *r)
{
    /* SET_SURFACE_FORMAT zeta: 1 = Z16, else Z24S8 (as nv2a_vk.c). */
    return (((r[0x208 / 4] >> 4) & 0xF) == 1) ? 0xFFFFu : 0xFFFFFFu;
}

/* NV2A 0x200 NEVER .. 0x207 ALWAYS, deko3d Never 1 .. Always 8. */
static DkCompareOp cmp_op(uint32_t v, uint32_t dflt)
{
    if (v < 0x200 || v > 0x207) v = dflt;
    return (DkCompareOp)(v - 0x200 + 1);
}

static DkStencilOp stencil_op(uint32_t v)
{
    switch (v) {
    case 0:      return DkStencilOp_Keep;
    case 0x1E01: return DkStencilOp_Replace;
    case 0x1E02: return DkStencilOp_Incr;
    case 0x1E03: return DkStencilOp_Decr;
    case 0x150A: return DkStencilOp_Invert;
    case 0x8507: return DkStencilOp_IncrWrap;
    case 0x8508: return DkStencilOp_DecrWrap;
    default:     return DkStencilOp_Keep;
    }
}

static DkBlendFactor blend_factor(uint32_t v)
{
    switch (v) {
    case 0: return DkBlendFactor_Zero;
    case 1: return DkBlendFactor_One;
    case 0x300: return DkBlendFactor_SrcColor;
    case 0x301: return DkBlendFactor_InvSrcColor;
    case 0x302: return DkBlendFactor_SrcAlpha;
    case 0x303: return DkBlendFactor_InvSrcAlpha;
    case 0x304: return DkBlendFactor_DstAlpha;
    case 0x305: return DkBlendFactor_InvDstAlpha;
    case 0x306: return DkBlendFactor_DstColor;
    case 0x307: return DkBlendFactor_InvDstColor;
    case 0x308: return DkBlendFactor_SrcAlphaSaturate;
    case 0x8001: return DkBlendFactor_ConstColor;
    case 0x8002: return DkBlendFactor_InvConstColor;
    case 0x8003: return DkBlendFactor_ConstAlpha;
    case 0x8004: return DkBlendFactor_InvConstAlpha;
    default: return DkBlendFactor_One;
    }
}

static DkBlendOp blend_op(uint32_t v)
{
    switch (v) {
    case 0x800A: return DkBlendOp_Sub;
    case 0x800B: return DkBlendOp_RevSub;
    case 0x8007: return DkBlendOp_Min;
    case 0x8008: return DkBlendOp_Max;
    default: return DkBlendOp_Add;
    }
}

/* Fixed-function state of a draw, emitted only when it changed since the
 * last draw of the command list. */
typedef struct {
    uint32_t cull, cullmode, front;
    uint32_t dtest, dwrite, dop;
    uint32_t stest, sfail, szfail, spass, sop, smask, swrite, sref;
    uint32_t blend, bsrc, bdst, beq, bcolor, cmask;
} DrawState;
static DrawState s_ds;

/* RECOMP_DK_DIAG=1: every 6 s the next of these, its number on the stats
 * line (M0..M5), to find what hides a part of the picture (the road,
 * 2026-12-10): 0 as is, 1 no culling, 2 no depth test, 3 no stencil test,
 * 4 no alpha test, 5 every texture white. */
static int s_diag = -1, s_diag_mode;
static DkImg s_white;

static void diag_tick(void)
{
    int m;
    if (s_diag < 0) {
        const char *e = getenv("RECOMP_DK_DIAG");
        s_diag = e && e[0] == '1';
    }
    if (!s_diag)
        return;
    if (!s_white.mem) {
        if (img_make(&s_white, 1, 1, 1, DkImageFormat_BGRA8_Unorm, DkImageFlags_UsageRender, 0)) {
            dkCmdBufBindRenderTarget(s_cb, &s_white.view, NULL);
            dkCmdBufClearColorFloat(s_cb, 0, DkColorMask_RGBA, 1.0f, 1.0f, 1.0f, 1.0f);
            dkCmdBufBarrier(s_cb, DkBarrier_Fragments, DkInvalidateFlags_Image);
            s_rt = NULL;
            s_rt_depth = NULL;
        }
    }
    m = (int)((ns_now() / 6000000000ull) % 6);
    if (m != s_diag_mode) {
        s_diag_mode = m;
        s_ds_valid = 0;
        LOGE("diag: mode %d\n", m);
    }
}

static void apply_state(const uint32_t *r, int has_depth)
{
    DrawState d;
    memset(&d, 0, sizeof d);
    d.cull = r[0x308 / 4] != 0;
    d.cullmode = r[0x39C / 4];
    d.front = r[0x3A0 / 4];
    d.dtest = has_depth && r[0x30C / 4];
    d.dwrite = has_depth && r[0x35C / 4];
    d.dop = r[0x354 / 4];
    d.stest = has_depth && r[0x32C / 4];
    if (d.stest) {
        d.sfail = r[0x370 / 4]; d.szfail = r[0x374 / 4]; d.spass = r[0x378 / 4];
        d.sop = r[0x364 / 4]; d.smask = r[0x36C / 4] & 0xFF; d.swrite = r[0x360 / 4] & 0xFF;
        d.sref = r[0x368 / 4] & 0xFF;
    }
    if (r[0x304 / 4]) {
        d.blend = 1; d.bsrc = r[0x344 / 4]; d.bdst = r[0x348 / 4]; d.beq = r[0x350 / 4];
    }
    d.bcolor = r[0x34C / 4];
    {
        uint32_t cm = r[0x358 / 4], m = 0;
        if (cm & 0x00010000u) m |= DkColorMask_R;
        if (cm & 0x00000100u) m |= DkColorMask_G;
        if (cm & 0x00000001u) m |= DkColorMask_B;
        if (cm & 0x01000000u) m |= DkColorMask_A;
        d.cmask = m;
    }
    switch (s_diag_mode) {                   /* RECOMP_DK_DIAG: one test at a time */
    case 1: d.cull = 0; break;
    case 2: d.dtest = 0; break;
    case 3: d.stest = 0; d.sfail = d.szfail = d.spass = d.sop = d.smask = d.swrite = d.sref = 0; break;
    default: break;
    }
    if (s_ds_valid && !memcmp(&d, &s_ds, sizeof d))
        return;
    if (!s_ds_valid || d.cull != s_ds.cull || d.cullmode != s_ds.cullmode || d.front != s_ds.front) {
        DkRasterizerState rs;
        dkRasterizerStateDefaults(&rs);
        rs.cullMode = !d.cull ? DkFace_None
                    : d.cullmode == 0x404 ? DkFace_Front
                    : d.cullmode == 0x408 ? DkFace_FrontAndBack : DkFace_Back;
        /* NV2A winding as seen on screen. Not turned over with clip y: on
         * the console that culled the road and showed the buildings' inner
         * faces (DK10's mode 1, no culling, brought both right). The two
         * flips cancel: deko3d's clip y points up. RECOMP_DK_FRONT=1 turns
         * it over. */
        {
            static int flip = -1;
            if (flip < 0) {
                const char *e = getenv("RECOMP_DK_FRONT");
                flip = e && e[0] == '1';
            }
            rs.frontFace = (d.front == 0x901) != (flip != 0) ? DkFrontFace_CCW : DkFrontFace_CW;
        }
        /* As nv2a_vk.c: depth clamped, not clipped. The NV2A clips no depth;
         * the road under the camera reaches past the near plane and went
         * missing without it (DK8, 2026-12-10). RECOMP_DK_DEPTHCLAMP=0 off. */
        {
            static int clamp = -1;
            if (clamp < 0) {
                const char *e = getenv("RECOMP_DK_DEPTHCLAMP");
                clamp = !(e && e[0] == '0');
            }
            rs.depthClampEnable = clamp;
        }
        dkCmdBufBindRasterizerState(s_cb, &rs);
    }
    if (!s_ds_valid || memcmp(&d.dtest, &s_ds.dtest, 11 * sizeof(uint32_t))) {
        DkDepthStencilState ds;
        dkDepthStencilStateDefaults(&ds);
        ds.depthTestEnable = d.dtest;
        ds.depthWriteEnable = d.dwrite;
        ds.depthCompareOp = cmp_op(d.dop, 0x203);
        ds.stencilTestEnable = d.stest;
        ds.stencilFrontFailOp = ds.stencilBackFailOp = stencil_op(d.sfail);
        ds.stencilFrontPassOp = ds.stencilBackPassOp = stencil_op(d.spass);
        ds.stencilFrontDepthFailOp = ds.stencilBackDepthFailOp = stencil_op(d.szfail);
        ds.stencilFrontCompareOp = ds.stencilBackCompareOp = cmp_op(d.sop, 0x207);
        dkCmdBufBindDepthStencilState(s_cb, &ds);
        if (d.stest)
            dkCmdBufSetStencil(s_cb, DkFace_FrontAndBack, (uint8_t)d.swrite, (uint8_t)d.sref,
                               (uint8_t)d.smask);
    }
    if (!s_ds_valid || d.blend != s_ds.blend || d.bsrc != s_ds.bsrc || d.bdst != s_ds.bdst
        || d.beq != s_ds.beq) {
        DkColorState cs;
        dkColorStateDefaults(&cs);
        cs.blendEnableMask = d.blend ? 1 : 0;
        dkCmdBufBindColorState(s_cb, &cs);
        if (d.blend) {
            DkBlendState bs;
            dkBlendStateDefaults(&bs);
            bs.colorBlendOp = bs.alphaBlendOp = blend_op(d.beq);
            bs.srcColorBlendFactor = bs.srcAlphaBlendFactor = blend_factor(d.bsrc);
            bs.dstColorBlendFactor = bs.dstAlphaBlendFactor = blend_factor(d.bdst);
            dkCmdBufBindBlendState(s_cb, 0, &bs);
        }
    }
    if (!s_ds_valid || d.cmask != s_ds.cmask) {
        DkColorWriteState cw;
        dkColorWriteStateDefaults(&cw);
        cw.masks = d.cmask;
        dkCmdBufBindColorWriteState(s_cb, &cw);
    }
    if (!s_ds_valid || d.bcolor != s_ds.bcolor) {
        float bc[4];
        argb_vec4(d.bcolor, bc);
        dkCmdBufSetBlendConst(s_cb, bc[0], bc[1], bc[2], bc[3]);
    }
    s_ds = d;
    s_ds_valid = 1;
}

/* SET_SURFACE_CLIP as the scissor, in s's stored pixels (nv2a_vk.c). */
static void surface_scissor(const uint32_t *r, const DkSurf *s)
{
    uint32_t x0 = (r[0x200 / 4] & 0xFFFF) * s->aa_sx, x1 = x0 + (r[0x200 / 4] >> 16) * s->aa_sx;
    uint32_t y0 = (r[0x204 / 4] & 0xFFFF) * s->aa_sy, y1 = y0 + (r[0x204 / 4] >> 16) * s->aa_sy;
    DkScissor sc;
    sc.x = 0; sc.y = 0; sc.width = s->dw; sc.height = s->dh;
    if (x1 > s->w) x1 = s->w;
    if (y1 > s->h) y1 = s->h;
    if (x1 > x0 && y1 > y0) {
        sc.x = to_stored(x0, s->dw, s->w);
        sc.y = to_stored(y0, s->dh, s->h);
        sc.width = to_stored(x1, s->dw, s->w) - sc.x;
        sc.height = to_stored(y1, s->dh, s->h) - sc.y;
    }
    set_scissor(&sc);
}

static void psh_key(const uint32_t *r, Nv2aPshKey *k)
{
    int i;
    memset(k, 0, sizeof *k);
    for (i = 0; i < 8; i++) {
        k->color_icw[i] = r[0xAC0 / 4 + i];
        k->color_ocw[i] = r[0x1E40 / 4 + i];
        k->alpha_icw[i] = r[0x260 / 4 + i];
        k->alpha_ocw[i] = r[0xAA0 / 4 + i];
    }
    k->control = r[0x1E60 / 4];
    k->final0 = r[0x288 / 4];
    k->final1 = r[0x28C / 4];
    k->shader_program = r[0x1E70 / 4];
    k->other_input = r[0x1E78 / 4];
}

/* ── Vertices ─────────────────────────────────────────────────────── */

typedef struct { const uint8_t *lo, *hi; uint32_t at; } VRun;

static uint32_t elem_bytes(uint32_t type, uint32_t size)
{
    switch (type) {
    case 0: return 4;
    case 2: return 4 * size;
    case 4: return size;
    default: return 2 * size;
    }
}

/* Direct attributes whose bytes overlap are copied as one run. */
static uint32_t vertex_runs(const Nv2aRawBatch *b, uint16_t direct, VRun *run, int *of_run)
{
    uint32_t nv = b->vertex_count, nrun = 0, a, i;
    for (a = 0; a < NV2A_RAW_ATTRS; a++) {
        const uint8_t *lo, *hi;
        if (!(direct & (1u << a)))
            continue;
        lo = (const uint8_t *)((uintptr_t)b->direct[a].ptr & ~(uintptr_t)3);
        hi = b->direct[a].ptr + (size_t)(nv - 1) * b->direct[a].stride
           + elem_bytes(b->direct[a].type, b->direct[a].size);
        for (i = 0; i < nrun; i++)
            if (lo <= run[i].hi && run[i].lo <= hi)
                break;
        if (i == nrun) {
            run[nrun].lo = lo;
            run[nrun].hi = hi;
            nrun++;
        } else {
            if (lo < run[i].lo) run[i].lo = lo;
            if (hi > run[i].hi) run[i].hi = hi;
        }
        of_run[a] = (int)i;
    }
    for (i = 0; i + 1 < nrun; ) {
        uint32_t j;
        for (j = i + 1; j < nrun; j++)
            if (run[j].lo <= run[i].hi && run[i].lo <= run[j].hi)
                break;
        if (j == nrun) { i++; continue; }
        if (run[j].lo < run[i].lo) run[i].lo = run[j].lo;
        if (run[j].hi > run[i].hi) run[i].hi = run[j].hi;
        for (a = 0; a < NV2A_RAW_ATTRS; a++) {
            if (!(direct & (1u << a)))
                continue;
            if (of_run[a] == (int)j) of_run[a] = (int)i;
            else if (of_run[a] == (int)(nrun - 1)) of_run[a] = (int)j;
        }
        run[j] = run[nrun - 1];
        nrun--;
    }
    return nrun;
}

/* The deko3d attribute format of a direct attribute; 0: convert to float4. */
static int vertex_format(uint32_t type, uint32_t size, DkVtxAttribState *as)
{
    static const DkVtxAttribSize s32[5] = { 0, DkVtxAttribSize_1x32, DkVtxAttribSize_2x32,
                                            DkVtxAttribSize_3x32, DkVtxAttribSize_4x32 };
    static const DkVtxAttribSize s16[5] = { 0, DkVtxAttribSize_1x16, DkVtxAttribSize_2x16,
                                            DkVtxAttribSize_3x16, DkVtxAttribSize_4x16 };
    static const DkVtxAttribSize s8[5] = { 0, DkVtxAttribSize_1x8, DkVtxAttribSize_2x8,
                                           DkVtxAttribSize_3x8, DkVtxAttribSize_4x8 };
    if (size < 1 || size > 4)
        return 0;
    switch (type) {
    case 0: as->size = DkVtxAttribSize_4x8; as->type = DkVtxAttribType_Unorm; as->isBgra = 1; return 1;
    case 1: as->size = s16[size]; as->type = DkVtxAttribType_Snorm; return 1;
    case 2: as->size = s32[size]; as->type = DkVtxAttribType_Float; return 1;
    case 4: as->size = s8[size]; as->type = DkVtxAttribType_Unorm; return 1;
    case 5: as->size = s16[size]; as->type = DkVtxAttribType_Sscaled; return 1;
    default: return 0;
    }
}

static void attr_to_float4(const Nv2aRawBatch *b, uint32_t a, uint32_t v, float out[4])
{
    const uint8_t *p = b->direct[a].ptr + (size_t)v * b->direct[a].stride;
    uint32_t size = b->direct[a].size, c;
    out[0] = out[1] = out[2] = 0.0f;
    out[3] = 1.0f;
    switch (b->direct[a].type) {
    case 0:
        out[0] = p[2] / 255.0f; out[1] = p[1] / 255.0f; out[2] = p[0] / 255.0f; out[3] = p[3] / 255.0f;
        break;
    case 1:
        for (c = 0; c < size && c < 4; c++) {
            int16_t s; memcpy(&s, p + 2 * c, 2);
            out[c] = s / 32767.0f < -1.0f ? -1.0f : s / 32767.0f;
        }
        break;
    case 2:
        for (c = 0; c < size && c < 4; c++) memcpy(&out[c], p + 4 * c, 4);
        break;
    case 4:
        for (c = 0; c < size && c < 4; c++) out[c] = p[c] / 255.0f;
        break;
    default:
        for (c = 0; c < size && c < 4; c++) { int16_t s; memcpy(&s, p + 2 * c, 2); out[c] = (float)s; }
        break;
    }
}

static int upload_vertices(const Nv2aRawBatch *b)
{
    VRun run[NV2A_RAW_ATTRS];
    int of_run[NV2A_RAW_ATTRS];
    uint32_t slot[NV2A_RAW_ATTRS], np = 0, nrun, a, i, v;
    uint32_t nv = b->vertex_count, bytes = 0, pack_at, const_at;
    uint16_t direct = 0, conv, cdirect = 0;
    DkVtxAttribState as[NV2A_RAW_ATTRS];
    DkVtxBufferState bs[NV2A_RAW_ATTRS];
    DkBufExtents ext[NV2A_RAW_ATTRS];
    DkGpuAddr ga;
    uint8_t *dst;

    if (!nv)
        return 0;
    memset(as, 0, sizeof as);
    for (a = 0; a < NV2A_RAW_ATTRS; a++) {
        if (!(b->attr_direct & (1u << a)))
            continue;
        if (vertex_format(b->direct[a].type, b->direct[a].size, &as[a]))
            direct |= (uint16_t)(1u << a);
        else
            cdirect |= (uint16_t)(1u << a);
    }
    conv = b->attr_present & (uint16_t)~direct;
    nrun = vertex_runs(b, direct, run, of_run);
    for (i = 0; i < nrun; i++) {
        run[i].at = bytes;
        bytes += align_up((uint32_t)(run[i].hi - run[i].lo), 16);
    }
    for (a = 0; a < NV2A_RAW_ATTRS; a++)
        if (conv & (1u << a))
            slot[np++] = a;
    pack_at = bytes;
    s_st.vtx_bytes += bytes + (uint64_t)nv * np * 16;
    s_st.conv_verts += np ? nv : 0;
    bytes += nv * np * 16;
    const_at = bytes;
    bytes += NV2A_RAW_ATTRS * 16;
    dst = (uint8_t *)ring_alloc(bytes, 16, &ga);
    if (!dst)
        return 0;
    for (i = 0; i < nrun; i++)
        memcpy(dst + run[i].at, run[i].lo, (size_t)(run[i].hi - run[i].lo));
    if (np) {
        float *out = (float *)(dst + pack_at);
        static float tmp[4];
        for (v = 0; v < nv; v++)
            for (i = 0; i < np; i++) {
                if (cdirect & (1u << slot[i]))
                    attr_to_float4(b, slot[i], v, tmp);
                else
                    memcpy(tmp, b->attrs + ((size_t)v * NV2A_RAW_ATTRS + slot[i]) * 4, 16);
                memcpy(out + ((size_t)v * np + i) * 4, tmp, 16);
            }
    }
    memcpy(dst + const_at, b->attr_const, NV2A_RAW_ATTRS * 16);

    for (a = 0; a < NV2A_RAW_ATTRS; a++) {
        as[a].bufferId = a;
        as[a].offset = 0;
        bs[a].divisor = 0;
        if (direct & (1u << a)) {
            uint32_t off = run[of_run[a]].at + (uint32_t)(b->direct[a].ptr - run[of_run[a]].lo);
            bs[a].stride = b->direct[a].stride;
            ext[a].addr = ga + off;
            ext[a].size = bytes - off;
        } else if (conv & (1u << a)) {
            for (i = 0; i < np && slot[i] != a; i++) { }
            as[a].size = DkVtxAttribSize_4x32;
            as[a].type = DkVtxAttribType_Float;
            as[a].isBgra = 0;
            bs[a].stride = np * 16;
            ext[a].addr = ga + pack_at + i * 16;
            ext[a].size = nv * np * 16 - i * 16;
        } else {
            /* Absent: the title's SET_VERTEX_DATA* value, stride 0. */
            as[a].size = DkVtxAttribSize_4x32;
            as[a].type = DkVtxAttribType_Float;
            as[a].isBgra = 0;
            bs[a].stride = 0;
            ext[a].addr = ga + const_at + a * 16;
            ext[a].size = 16;
        }
    }
    dkCmdBufBindVtxAttribState(s_cb, as, NV2A_RAW_ATTRS);
    dkCmdBufBindVtxBufferState(s_cb, bs, NV2A_RAW_ATTRS);
    dkCmdBufBindVtxBuffers(s_cb, 0, ext, NV2A_RAW_ATTRS);
    return 1;
}

/* std140 blocks (gl_vsh.c / gl_psh.c, Vulkan dialect), as nv2a_vk.c. */
typedef struct {
    float surf[4];
    float m[16];
    float vpoff[4];
    float aa[2];
    int32_t xform;
    int32_t pad;
    float mv[16];
    float fogplane[4];
    float fog0[4], fog1[4];
} VsBlock;

typedef struct {
    float tscale[4][4];          /* vec2 array: 16-byte elements */
    float c0[8][4], c1[8][4];
    float fc0[4], fc1[4];
    float fog[4];
    int32_t afunc;
    float aref;
    float odim[2];               /* u_odim: the speed blur's dimming (blur_dim) */
} FsBlock;

#define DK_CONST_SIZE (192 * 16)

/* gl_vsh.c's VsF (std140): what the NV2A's transform unit does to a
 * fixed-function vertex besides the position. */
typedef struct {
    int32_t on[4];               /* lighting, light mask, colour material */
    int32_t tg[4][4];            /* texgen S T R Q per stage, gl_vsh.c's codes */
    float   tgp[16][4];          /* texgen planes */
    float   tm[16][4];           /* texture matrix rows, identity where off */
    float   amb[4];              /* scene ambient, material alpha */
    float   la[8][4], ld[8][4], lp[8][4], lt[8][4], lv[8][4], ls[8][4];
} FfpBlock;

static float regf(const uint32_t *r, uint32_t method)
{
    float f;
    memcpy(&f, &r[method / 4], 4);
    return f;
}

static int texgen_code(uint32_t m)
{
    switch (m) {
    case 0x2400: return 1;       /* EYE_LINEAR */
    case 0x2401: return 2;       /* OBJECT_LINEAR */
    case 0x2402: return 3;       /* SPHERE_MAP */
    case 0x8512: return 4;       /* REFLECTION_MAP */
    case 0x8511: return 5;       /* NORMAL_MAP */
    default:     return 0;
    }
}

static void ffp_block(const uint32_t *r, FfpBlock *f)
{
    uint32_t st, k, i, mask;

    memset(f, 0, sizeof *f);
    for (st = 0; st < 4; st++) {
        int tmon = r[(0x420 + st * 4) / 4] != 0;
        for (k = 0; k < 4; k++) {
            f->tg[st][k] = texgen_code(r[(0x3C0 + st * 16 + k * 4) / 4]);
            for (i = 0; i < 4; i++)
                f->tgp[st * 4 + k][i] = regf(r, 0x840 + st * 64 + k * 16 + i * 4);
        }
        for (k = 0; k < 16; k++)
            f->tm[st * 4 + k / 4][k % 4] = tmon ? regf(r, 0x6C0 + st * 64 + k * 4)
                                                : (k / 4 == k % 4 ? 1.0f : 0.0f);
    }
    f->amb[0] = regf(r, 0xA10);
    f->amb[1] = regf(r, 0xA14);
    f->amb[2] = regf(r, 0xA18);
    f->amb[3] = regf(r, 0x3B4);
    if (!r[0x314 / 4])
        return;                  /* lighting off: the lights stay zero */
    mask = r[0x3BC / 4];
    f->on[0] = 1;
    f->on[1] = (int32_t)(mask & 0xFFFF);
    f->on[2] = (int32_t)r[0x298 / 4];
    for (i = 0; i < 8; i++) {
        uint32_t b = 0x1000 + i * 0x80;
        if (!((mask >> (2 * i)) & 3))
            continue;
        for (k = 0; k < 3; k++) {
            f->la[i][k] = regf(r, b + 0x00 + k * 4);
            f->ld[i][k] = regf(r, b + 0x0C + k * 4);
            f->lp[i][k] = regf(r, b + 0x5C + k * 4);
            f->lt[i][k] = regf(r, b + 0x68 + k * 4);
            f->lv[i][k] = regf(r, b + 0x34 + k * 4);
            f->ls[i][k] = regf(r, b + 0x4C + k * 4);
        }
        f->lp[i][3] = regf(r, b + 0x24);
        f->ls[i][3] = regf(r, b + 0x58);
    }
}

/* NV097 primitive (1 points .. 10 polygon): deko3d has them all. */
static int dk_prim(uint32_t p, DkPrimitive *out)
{
    static const DkPrimitive map[11] = {
        DkPrimitive_Points, DkPrimitive_Points, DkPrimitive_Lines, DkPrimitive_LineLoop,
        DkPrimitive_LineStrip, DkPrimitive_Triangles, DkPrimitive_TriangleStrip,
        DkPrimitive_TriangleFan, DkPrimitive_Quads, DkPrimitive_QuadStrip, DkPrimitive_Polygon,
    };
    if (p < 1 || p > 10)
        return 0;
    *out = map[p];
    return 1;
}

/* ── Context ──────────────────────────────────────────────────────── */

/* ── deko3d's memory, guarded ─────────────────────────────────────────
 *
 * Memory blocks come from the heap. Something wrote GPU command words past
 * the end of one, into the next heap chunk's header, and the game died in
 * malloc much later (consoles runs, DEKO3D and DK6: far 0x200207DE...).
 * Each allocation gets a guard page after it; every flip checks the guards
 * and names the block that was overrun. deko3d's own error reports go to
 * the log too. RECOMP_DK_GUARD=0: plain allocations. */
#define DK_GUARD 0x1000u
#define DK_GUARD_MAX 8192
#define DK_GUARD_BYTE 0xA5u
typedef struct { uint8_t *p; size_t size; uint32_t frame; } GuardRec;
static GuardRec s_guard[DK_GUARD_MAX];
static int      s_nguard, s_guard_on = -1, s_guard_reports;
static Mutex    s_guard_mx;

static int guard_bad(const GuardRec *g)
{
    uint32_t i;
    for (i = 0; i < 256; i++)
        if (g->p[g->size + i] != DK_GUARD_BYTE)
            return 1;
    return 0;
}

static void guard_report(const GuardRec *g, const char *when)
{
    const uint32_t *w = (const uint32_t *)(g->p + g->size);
    if (s_guard_reports++ >= 12)
        return;
    LOGE("GUARD: %s: block %p, %zu bytes (made at frame %u), overrun; past its end: "
         "%08X %08X %08X %08X %08X %08X %08X %08X\n", when, (void *)g->p, g->size, g->frame,
         w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
}

static DkResult guard_alloc(void *user, size_t align, size_t size, void **out)
{
    uint8_t *p;
    (void)user;
    if (align < 16)
        align = 16;
    p = (uint8_t *)aligned_alloc(align, (size + DK_GUARD + align - 1) & ~(align - 1));
    if (!p)
        return DkResult_OutOfMemory;
    memset(p + size, DK_GUARD_BYTE, DK_GUARD);
    mutexLock(&s_guard_mx);
    if (s_nguard < DK_GUARD_MAX) {
        s_guard[s_nguard].p = p;
        s_guard[s_nguard].size = size;
        s_guard[s_nguard].frame = s_frame;
        s_nguard++;
    }
    mutexUnlock(&s_guard_mx);
    *out = p;
    return DkResult_Success;
}

/* Freed blocks up to 2 MB wait here, filled with 0xDD, before going back
 * to the heap: a write after the free shows as a changed byte. */
#define DK_QUAR 16
#define DK_QUAR_BYTE 0xDDu
static GuardRec s_quar[DK_QUAR];
static int      s_nquar;

static void quar_check(GuardRec *q, const char *when)
{
    size_t i;
    for (i = 0; i < q->size; i += 64)
        if (q->p[i] != DK_QUAR_BYTE) {
            const uint32_t *w = (const uint32_t *)(q->p + i);
            if (s_guard_reports++ < 12)
                LOGE("GUARD: %s: block %p, %zu bytes (made at frame %u), written after its free "
                     "at +0x%zX: %08X %08X %08X %08X\n", when, (void *)q->p, q->size, q->frame,
                     i, w[0], w[1], w[2], w[3]);
            return;
        }
}

static void guard_free(void *user, void *mem)
{
    int i;
    (void)user;
    mutexLock(&s_guard_mx);
    for (i = 0; i < s_nguard; i++)
        if (s_guard[i].p == mem) {
            GuardRec g = s_guard[i];
            if (guard_bad(&g))
                guard_report(&g, "at free");
            s_guard[i] = s_guard[--s_nguard];
            if (g.size <= (2u << 20)) {
                if (s_nquar == DK_QUAR) {        /* the oldest goes back */
                    quar_check(&s_quar[0], "leaving quarantine");
                    free(s_quar[0].p);
                    memmove(s_quar, s_quar + 1, (DK_QUAR - 1) * sizeof *s_quar);
                    s_nquar--;
                }
                memset(g.p, DK_QUAR_BYTE, g.size);
                g.frame = s_frame;
                s_quar[s_nquar++] = g;
                mutexUnlock(&s_guard_mx);
                return;
            }
            break;
        }
    mutexUnlock(&s_guard_mx);
    free(mem);
}

/* Every flip: the guards still whole? */
static void guard_check(void)
{
    int i;
    if (s_guard_on <= 0)
        return;
    mutexLock(&s_guard_mx);
    for (i = 0; i < s_nguard; i++)
        if (guard_bad(&s_guard[i])) {
            guard_report(&s_guard[i], "at a flip");
            memset(s_guard[i].p + s_guard[i].size, DK_GUARD_BYTE, DK_GUARD);
        }
    for (i = 0; i < s_nquar; i++)
        if (s_quar[i].p[0] != DK_QUAR_BYTE || s_quar[i].p[s_quar[i].size / 2] != DK_QUAR_BYTE) {
            quar_check(&s_quar[i], "at a flip");
            memset(s_quar[i].p, DK_QUAR_BYTE, s_quar[i].size);
        }
    mutexUnlock(&s_guard_mx);
}

extern int switch_launcher_wanted(void) __attribute__((weak));
extern void switch_launcher_parked(void) __attribute__((weak));

static void dk_debug(void *user, const char *context, DkResult result, const char *message)
{
    (void)user;
    LOGE("deko3d: %s: result %d: %s\n", context ? context : "?", (int)result,
         message ? message : "");
    if (switch_log_flush_now)
        switch_log_flush_now();
}

static int ready(void)
{
    DkDeviceMaker dm;
    DkQueueMaker qm;
    DkCmdBufMaker cm;
    uint32_t i;

    if (s_state)
        return s_state > 0;
    s_state = -1;
    s_trace = getenv("RECOMP_GL_TRACE") != NULL;
    {
        const char *e = getenv("RECOMP_GL_SCALE");
        double k = e ? strtod(e, NULL) : 1.0;
        if (!(k > 0.0)) k = 1.0;
        s_scale = k < 0.5 ? 0.5 : k > 4.0 ? 4.0 : k;
    }
    nv2a_shader_vk = 1;                     /* the generators' Vulkan dialect */
    nv2a_shader_ffp_ext = 1;                /* texgen, texture matrices, lighting (gl_vsh.c) */

    dkDeviceMakerDefaults(&dm);
    dm.cbDebug = dk_debug;
    {
        const char *e = getenv("RECOMP_DK_GUARD");
        s_guard_on = e && e[0] == '1';      /* off by default: a cost per frame */
    }
    if (s_guard_on) {
        mutexInit(&s_guard_mx);
        dm.cbAlloc = guard_alloc;
        dm.cbFree = guard_free;
    }
    s_dev = dkDeviceCreate(&dm);
    if (!s_dev) {
        LOGE("dkDeviceCreate failed\n");
        return 0;
    }

    /* Swapchain: three RGBA8 images in one block. */
    {
        DkImageLayoutMaker lm;
        DkImageLayout layout;
        uint32_t size, align;
        const DkImage *imgs[DK_SC_IMAGES];
        dkImageLayoutMakerDefaults(&lm, s_dev);
        lm.flags = DkImageFlags_UsageRender | DkImageFlags_UsagePresent | DkImageFlags_Usage2DEngine;
        lm.format = DkImageFormat_RGBA8_Unorm;
        lm.dimensions[0] = DK_SC_W;
        lm.dimensions[1] = DK_SC_H;
        dkImageLayoutInitialize(&layout, &lm);
        align = dkImageLayoutGetAlignment(&layout);
        size = align_up((uint32_t)dkImageLayoutGetSize(&layout), align);
        s_sc_mem = block_make(size * DK_SC_IMAGES, DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image);
        if (!s_sc_mem) {
            LOGE("swapchain memory failed\n");
            return 0;
        }
        for (i = 0; i < DK_SC_IMAGES; i++) {
            dkImageInitialize(&s_sc_img[i], &layout, s_sc_mem, i * size);
            dkImageViewDefaults(&s_sc_view[i], &s_sc_img[i]);
            imgs[i] = &s_sc_img[i];
        }
        {
            DkSwapchainMaker sm;
            NWindow *win = nwindowGetDefault();
            nwindowSetDimensions(win, DK_SC_W, DK_SC_H);
            dkSwapchainMakerDefaults(&sm, s_dev, win, imgs, DK_SC_IMAGES);
            s_swapchain = dkSwapchainCreate(&sm);
            if (!s_swapchain) {
                LOGE("dkSwapchainCreate failed\n");
                return 0;
            }
        }
    }

    dkQueueMakerDefaults(&qm, s_dev);
    qm.flags = DkQueueFlags_Graphics;
    s_queue = dkQueueCreate(&qm);
    if (!s_queue) {
        LOGE("dkQueueCreate failed\n");
        return 0;
    }

    dkCmdBufMakerDefaults(&cm, s_dev);
    cm.cbAddMem = cmd_add_mem;
    s_cb = dkCmdBufCreate(&cm);
    for (i = 0; i < DK_FRAMES; i++) {
        Frame *f = &s_fr[i];
        f->cmd_mem = cmd_block(DK_CMD_BYTES);
        f->ring = block_make(DK_RING_BYTES, DkMemBlockFlags_CpuCached | DkMemBlockFlags_GpuCached);
        f->desc = block_make(DK_MAX_DESC * DK_DESC_SIZE, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
        if (!f->cmd_mem || !f->ring || !f->desc) {
            LOGE("frame memory failed\n");
            return 0;
        }
        f->ring_cpu = (uint8_t *)dkMemBlockGetCpuAddr(f->ring);
        f->ring_gpu = dkMemBlockGetGpuAddr(f->ring);
        f->desc_cpu = (uint8_t *)dkMemBlockGetCpuAddr(f->desc);
        f->desc_gpu = dkMemBlockGetGpuAddr(f->desc);
        f->ts_mem = block_make(DK_TS_BYTES, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
    }
    s_samp_mem = block_make(DK_MAX_SAMPLERS * DK_DESC_SIZE, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
    if (!s_samp_mem) {
        LOGE("sampler memory failed\n");
        return 0;
    }
    s_samp_cpu = (uint8_t *)dkMemBlockGetCpuAddr(s_samp_mem);
    sampler_get(0);
    if (!img_make(&s_dummy, 1, 1, 1, DkImageFormat_BGRA8_Unorm, 0, DkMemBlockFlags_ZeroFillInit)
        || !img_make(&s_dummy_cube, 1, 1, 6, DkImageFormat_BGRA8_Unorm, 0, DkMemBlockFlags_ZeroFillInit)) {
        LOGE("dummy textures failed\n");
        return 0;
    }
    pack_load();
    s_fi = 0;
    frame_begin();
    s_state = 1;
    fprintf(stderr, "  [DK] ready: swapchain %ux%u x%u, render scale %g, %u packed shaders\n",
            DK_SC_W, DK_SC_H, DK_SC_IMAGES, s_scale, s_npack);
    return 1;
}

/* ── Frame log (RECOMP_DK_FRAMELOG=<n>) ───────────────────────────────
 *
 * How two frames every <n> are put together: every clear and blit,
 * and runs of draws with the same target, transform, primitive and
 * sampled images (a surface sampled is marked "rt"), with their count. To
 * see where a picture comes from without a capture tool. */
static int      s_flog = -1;          /* the frame to log, 0: off */
static char     s_flog_sig[1536];
/* Capture from the menu (nv2a_dk_capture): two frames logged in detail --
 * every texture stage's registers, the shader stages and the blend -- and
 * the shown surface and the surfaces sampled dumped as BMPs. */
static uint32_t s_cap_at;             /* first captured frame, 0: none */

static int cap_on(void)
{
    return s_cap_at && s_frame >= s_cap_at && s_frame <= s_cap_at + 1;
}

int nv2a_dk_capturing(void) { return cap_on(); }

void nv2a_dk_capture(uint32_t delay)
{
    s_cap_at = s_frame + (delay ? delay : 1);
    fprintf(stderr, "  [DKF] capture armed: frames %u-%u\n", s_cap_at, s_cap_at + 1);
}
static uint32_t s_flog_n;

static int flog_on(void)
{
    if (s_flog < 0) {
        const char *e = getenv("RECOMP_DK_FRAMELOG");
        s_flog = e ? atoi(e) : 0;
    }
    /* every <n> frames, two frames each time */
    return cap_on()
        || (s_flog > 0 && s_frame >= (uint32_t)s_flog && s_frame % (uint32_t)s_flog <= 1);
}

static void flog_flush(void)
{
    if (s_flog_n)
        fprintf(stderr, "  [DKF] %4u x %s\n", s_flog_n, s_flog_sig);
    s_flog_n = 0;
    s_flog_sig[0] = 0;
}

/* Pictures of a logged frame (RECOMP_DK_DUMP=1 beside the frame log): the
 * surface shown and the surfaces it sampled, as BMPs on the SD card, for
 * the first DUMP_EVENTS logged frames. */
#define DUMP_MAX 6
#define DUMP_EVENTS 12
#define DUMP_BYTES (24u << 20)
static int        s_dump_on = -1;
static int        s_dump_events;
static DkMemBlock s_dump_mem;
static uint32_t   s_dump_va[DUMP_MAX];
static int        s_ndump;

static void dump_want(uint32_t va)
{
    int i;
    if (s_dump_on < 0) {
        const char *e = getenv("RECOMP_DK_DUMP");
        s_dump_on = e && e[0] == '1';
    }
    if ((!s_dump_on && !cap_on()) || s_dump_events >= DUMP_EVENTS || !va)
        return;
    for (i = 0; i < s_ndump; i++)
        if (s_dump_va[i] == va)
            return;
    if (s_ndump < DUMP_MAX)
        s_dump_va[s_ndump++] = va;
}

typedef struct { uint32_t va, w, h, off; } DumpRec;
static DumpRec s_dump_rec[DUMP_MAX];
static int     s_ndump_rec;

/* At the flip, before the frame's list is finished: copy the wanted
 * surfaces out, tightly packed rows. */
static void dump_record(void)
{
    uint32_t off = 0;
    int i;
    s_ndump_rec = 0;
    if (!s_ndump)
        return;
    if (!s_dump_mem)
        s_dump_mem = block_make(DUMP_BYTES, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
    if (!s_dump_mem) {
        s_ndump = 0;
        return;
    }
    dkCmdBufBarrier(s_cb, DkBarrier_Fragments, 0);
    for (i = 0; i < s_ndump; i++) {
        DkSurf *sf = surf_find(s_dump_va[i]);
        uint32_t bytes;
        DkImageRect rc;
        DkCopyBuf cb;
        if (!sf)
            continue;
        surf_resolve(sf);
        dkCmdBufBarrier(s_cb, DkBarrier_Fragments, 0);
        bytes = sf->pw * sf->ph * 4;
        if (off + bytes > DUMP_BYTES)
            break;
        rc.x = 0; rc.y = 0; rc.z = 0; rc.width = sf->pw; rc.height = sf->ph; rc.depth = 1;
        memset(&cb, 0, sizeof cb);
        cb.addr = dkMemBlockGetGpuAddr(s_dump_mem) + off;
        dkCmdBufCopyImageToBuffer(s_cb, &sf->im.view, &rc, &cb, 0);
        s_dump_rec[s_ndump_rec].va = sf->va;
        s_dump_rec[s_ndump_rec].w = sf->pw;
        s_dump_rec[s_ndump_rec].h = sf->ph;
        s_dump_rec[s_ndump_rec].off = off;
        s_ndump_rec++;
        off = align_up(off + bytes, 256);
    }
    s_ndump = 0;
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

/* After the list ran: the copies as top-down 32-bit BMPs (image row 0 is
 * the file's first row, so the file shows the image as stored). */
static void dump_write(uint32_t frame)
{
    static uint32_t row[4096];
    const volatile uint32_t *src;
    char path[160];
    int i;
    if (!s_ndump_rec)
        return;
    dkQueueWaitIdle(s_queue);
    src = (const volatile uint32_t *)dkMemBlockGetCpuAddr(s_dump_mem);
    mkdir("sdmc:/switch/" XBOXRECOMP_APP_NAME "/dkdump", 0777);
    for (i = 0; i < s_ndump_rec; i++) {
        const DumpRec *d = &s_dump_rec[i];
        uint8_t hdr[54];
        uint32_t y, x;
        FILE *f;
        snprintf(path, sizeof path, "sdmc:/switch/%s/dkdump/f%05u_%08X_%ux%u.bmp",
                 XBOXRECOMP_APP_NAME, frame, d->va, d->w, d->h);
        if (!(f = fopen(path, "wb")) || d->w > 4096)
            continue;
        memset(hdr, 0, sizeof hdr);
        hdr[0] = 'B'; hdr[1] = 'M';
        put32(hdr + 2, 54 + d->w * d->h * 4);
        put32(hdr + 10, 54);
        put32(hdr + 14, 40);
        put32(hdr + 18, d->w);
        put32(hdr + 22, (uint32_t)-(int32_t)d->h);     /* top-down */
        hdr[26] = 1; hdr[28] = 32;
        fwrite(hdr, 1, sizeof hdr, f);
        for (y = 0; y < d->h; y++) {
            const volatile uint32_t *s = src + d->off / 4 + (size_t)y * d->w;
            for (x = 0; x < d->w; x++)
                row[x] = s[x];                     /* B G R A in memory: BMP's order */
            fwrite(row, 4, d->w, f);
        }
        fclose(f);
        fprintf(stderr, "  [DKF] dumped %s\n", path);
    }
    s_ndump_rec = 0;
    s_dump_events++;
}

/* DK49 (2026-12-17): during a frame capture, every texture a draw samples is
 * written as a BMP from the guest's bytes (once per content: cap_<va>_<hash>
 * .bmp) and checked against the image the cache holds: "cache ok", "cache
 * STALE" (the guest's bytes changed after the upload and the cache still
 * draws the old ones) or "not cached". The skid marks under the car come out
 * as yellow dashes (red/orange stripes before): which image they get. */
static void cap_tex(int stage, uint32_t va, const uint32_t *r, uint32_t base, char *sig, int *n, size_t cap)
{
    static uint32_t done[512];
    static int ndone;
    uint32_t fmt = r[base + 1], color = (fmt >> 8) & 0xFF;
    uint32_t w = 1u << ((fmt >> 20) & 0xF), h = 1u << ((fmt >> 24) & 0xF), bytes, hh, i;
    const char *st = "not cached";
    DkTex *t = NULL;

    if (!va || color == 0x0B || (r[base + 7] && !tex_size_from_format(color)))
        return;
    bytes = tex_bytes(color, w, h, 0);
    if (!bytes || bytes > (1u << 20))
        return;
    for (i = 0; i < DK_MAX_TEX; i++)
        if (s_tex[i].im.mem && s_tex[i].va == va && s_tex[i].color == color
            && s_tex[i].w == w && s_tex[i].h == h) {
            t = &s_tex[i];
            break;
        }
    hh = bytes_hash_full(va, bytes);
    if (t)
        st = t->stale ? "cache marked stale"
           : bytes_hash_full(va, t->chain) == t->scrub ? "cache ok" : "cache STALE";
    *n += snprintf(sig + *n, cap - (size_t)*n, " {t%d %ux%u %02X content %08X %s%s}", stage, w, h,
                   color, hh, st, t && t->hd.mem ? " +hd" : "");
    for (i = 0; i < (uint32_t)ndone; i++)
        if (done[i] == hh)
            return;
    if (ndone >= 512 || w * h > 256 * 256)
        return;
    done[ndone++] = hh;
    {
        static uint32_t px[256 * 256];
        Nv2aTexture nt;
        char path[160];
        FILE *f;
        memset(&nt, 0, sizeof nt);
        nt.offset = va; nt.width = w; nt.height = h; nt.color = color;
        nt.addr_u = nt.addr_v = 1;
        if (!nv2a_backend_decode_texture(&nt, px))
            return;
        snprintf(path, sizeof path, "sdmc:/switch/mcdub3remix-nx/dkdump/cap_%08X_%08X.bmp", va, hh);
        f = fopen(path, "wb");
        if (f) {
            uint8_t hdr[54] = { 'B', 'M' };
            uint32_t sz = 54 + w * h * 4, y;
            memcpy(hdr + 2, &sz, 4);
            hdr[10] = 54; hdr[14] = 40;
            memcpy(hdr + 18, &w, 4);
            memcpy(hdr + 22, &h, 4);
            hdr[26] = 1; hdr[28] = 32;
            fwrite(hdr, 1, 54, f);
            for (y = h; y-- > 0;)
                fwrite(px + (size_t)y * w, 4, w, f);
            fclose(f);
        }
    }
}

static void flog_draw(const Nv2aRawBatch *b, const DkSurf *s, const DkDepthBuf *d)
{
    char sig[1536];
    int i, n;
    const uint32_t *r = b->regs;
    int cap = cap_on();
    n = snprintf(sig, sizeof sig, "draw -> %08X (%ux%u%s) xform %u prim %u tex",
                 s->va, s->w, s->h, d ? " +z" : "", b->xform, b->prim);
    for (i = 0; i < 4; i++) {
        uint32_t base = (0x1B00u + (uint32_t)i * 0x40u) / 4;
        if (!(r[base + 3] & 0x40000000u) || !r[base])
            continue;
        n += snprintf(sig + n, sizeof sig - (size_t)n, " %d:%08X/%02X%s", i, b->tex_va[i],
                      (r[base + 1] >> 8) & 0xFF, surf_find(b->tex_va[i]) ? "rt" : "");
        if (cap)
            n += snprintf(sig + n, sizeof sig - (size_t)n,
                          "[fmt %08X addr %08X c0 %08X c1 %08X filt %08X rect %08X pal %08X/%08X]",
                          r[base + 1], r[base + 2], r[base + 3], r[base + 4], r[base + 5],
                          r[base + 7], r[base + 8], b->pal_va[i]);
        if (cap && !surf_find(b->tex_va[i]))
            cap_tex(i, b->tex_va[i], r, base, sig, &n, sizeof sig);
        if (surf_find(b->tex_va[i]))
            dump_want(b->tex_va[i]);
    }
    if (cap)
        n += snprintf(sig + n, sizeof sig - (size_t)n,
                      " | psh %08X blend %u %08X %08X eq %08X alphatest %u cull %u",
                      r[0x1E70 / 4], r[0x0304 / 4], r[0x0344 / 4], r[0x0348 / 4],
                      r[0x034C / 4], r[0x0300 / 4], r[0x0308 / 4]);
    if (strcmp(sig, s_flog_sig)) {
        flog_flush();
        snprintf(s_flog_sig, sizeof s_flog_sig, "%s", sig);
    }
    s_flog_n++;
}

/* ── On-screen stats (RECOMP_OSD=1) ───────────────────────────────── */

#define OSD_W 256
#define OSD_H 9
#define OSD_ZOOM 2
static int      s_osd_on = -1;
static DkImg    s_osd;
static int      s_osd_used;          /* width of the drawn line, 0: none yet */
static uint64_t s_osd_t0;
static uint32_t s_osd_f0;

/* Before the present: a new line every half second, blitted into the
 * swapchain image (bound as the target, after the scene). */
static void osd_draw(const DkImageView *dst_view)
{
    uint64_t now = ns_now();
    DkImageRect src, dst;

    if (s_osd_on < 0) {
        const char *e = getenv("RECOMP_OSD");
        s_osd_on = e && e[0] == '1';
        if (s_osd_on) {
            if (img_make(&s_osd, OSD_W, OSD_H, 1, DkImageFormat_BGRA8_Unorm,
                         DkImageFlags_Usage2DEngine, 0))
                dk_osd_start();
            else
                s_osd_on = 0;
        }
        s_osd_t0 = now;
        s_osd_f0 = s_frame;
    }
    if (!s_osd_on)
        return;
    if (now - s_osd_t0 >= 500000000ull) {
        static uint32_t px[OSD_W * OSD_H];
        char text[96];
        DkGpuAddr ga;
        void *buf;
        float fps = (float)(s_frame - s_osd_f0) * 1e9f / (float)(now - s_osd_t0);
        {
            int at = s_diag > 0 ? snprintf(text, sizeof text, "M%d  ", s_diag_mode) : 0;
            dk_osd_format(text + at, sizeof text - (size_t)at, fps);
        }
        s_osd_used = dk_osd_render(text, px, OSD_W, OSD_H);
        s_osd_t0 = now;
        s_osd_f0 = s_frame;
        if ((buf = ring_alloc(sizeof px, 256, &ga)) != NULL) {
            DkCopyBuf cb;
            DkImageRect rc = { 0, 0, 0, OSD_W, OSD_H, 1 };
            memcpy(buf, px, sizeof px);
            memset(&cb, 0, sizeof cb);
            cb.addr = ga;
            dkCmdBufCopyBufferToImage(s_cb, &cb, &s_osd.view, &rc, 0);
            dkCmdBufBarrier(s_cb, DkBarrier_Full, DkInvalidateFlags_Image);
        }
    }
    if (!s_osd_used)
        return;
    src.x = 0; src.y = 0; src.z = 0;
    src.width = (uint32_t)s_osd_used; src.height = OSD_H; src.depth = 1;
    dst.x = 8; dst.y = 8; dst.z = 0;
    dst.width = (uint32_t)s_osd_used * OSD_ZOOM; dst.height = OSD_H * OSD_ZOOM; dst.depth = 1;
    dkCmdBufBlitImage(s_cb, &s_osd.view, &src, dst_view, &dst, 0, 0);
}

/* ── Present passes (tools/dkpack/post) ─────────────────────────────
 *
 * The shown surface to the screen: a 2D-engine blit when nothing is asked
 * of the picture; otherwise FXAA (and CAS sharpening) scaling it in one
 * pass, or with FSR 1.0: FXAA at the picture's size, EASU up to the
 * screen's, RCAS. Their shaders are in the pack under fixed keys. */
#define DK_POST_VS   0xffffd0570000a001ull
#define DK_POST_FXAA 0xffffd0570000a002ull
#define DK_POST_EASU 0xffffd0570000a003ull
#define DK_POST_RCAS 0xffffd0570000a004ull

static DkImg s_post_a, s_post_b;

static const DkShader *pack_find_key(uint64_t key, uint32_t stage)
{
    PackEnt k, *e;
    k.key = key;
    k.stage = stage;
    e = (PackEnt *)bsearch(&k, s_pack, s_npack, sizeof *s_pack, pack_cmp);
    return e ? &e->shader : NULL;
}

static int post_img(DkImg *im, uint32_t w, uint32_t h)
{
    if (im->mem && im->w == w && im->h == h)
        return 1;
    if (im->mem)
        garbage_add(im->mem);
    memset(im, 0, sizeof *im);
    if (!img_make(im, w, h, 1, DkImageFormat_BGRA8_Unorm,
                  DkImageFlags_UsageRender | DkImageFlags_Usage2DEngine, 0)) {
        memset(im, 0, sizeof *im);
        return 0;
    }
    return 1;
}

/* One full-viewport pass: src sampled by fs into dst's (x, y, w, h). */
static void post_pass(const DkShader *fs, const DkImageView *src, const DkImageView *dst,
                      int x, int y, int w, int h, const float u[12])
{
    const DkShader *sh[2] = { pack_find_key(DK_POST_VS, DK_STAGE_VERT), fs };
    DkScissor sc = { (uint32_t)x, (uint32_t)y, (uint32_t)w, (uint32_t)h };
    DkViewport vp = { (float)x, (float)y, (float)w, (float)h, 0.0f, 1.0f };
    DkRasterizerState rs;
    DkDepthStencilState ds;
    DkColorState cs;
    DkColorWriteState cw;
    DkResHandle th;
    DkGpuAddr ga;
    float *ub;

    dkCmdBufBarrier(s_cb, DkBarrier_Fragments, DkInvalidateFlags_Image);
    dkCmdBufBindRenderTarget(s_cb, dst, NULL);
    ms_bind(1);
    dkCmdBufSetViewports(s_cb, 0, &vp, 1);
    dkCmdBufSetScissors(s_cb, 0, &sc, 1);
    dkRasterizerStateDefaults(&rs);
    rs.cullMode = DkFace_None;
    dkCmdBufBindRasterizerState(s_cb, &rs);
    dkDepthStencilStateDefaults(&ds);
    ds.depthTestEnable = false;
    ds.depthWriteEnable = false;
    dkCmdBufBindDepthStencilState(s_cb, &ds);
    dkColorStateDefaults(&cs);
    dkCmdBufBindColorState(s_cb, &cs);
    dkColorWriteStateDefaults(&cw);
    dkCmdBufBindColorWriteState(s_cb, &cw);
    dkCmdBufBindShaders(s_cb, DkStageFlag_Vertex | DkStageFlag_Fragment, sh, 2);
    ub = (float *)ring_alloc(64, DK_UNIFORM_BUF_ALIGNMENT, &ga);
    if (!ub)
        return;
    memcpy(ub, u, 12 * sizeof(float));
    dkCmdBufBindUniformBuffer(s_cb, DkStage_Vertex, 0, ga, 64);
    dkCmdBufBindUniformBuffer(s_cb, DkStage_Fragment, 0, ga, 64);
    th = dkMakeTextureHandle(desc_add(src), sampler_get(0x0303));   /* clamped, linear */
    dkCmdBufBindTextures(s_cb, DkStage_Fragment, 0, &th, 1);
    dkCmdBufBindVtxAttribState(s_cb, NULL, 0);
    dkCmdBufBindVtxBufferState(s_cb, NULL, 0);
    dkCmdBufDraw(s_cb, DkPrimitive_Triangles, 3, 1, 0, 0);
    s_ds_valid = 0;
}

/* The picture (pw x ph image, its drawn sw x sh) into the swapchain image's
 * rc with the passes the settings ask for. 0: not done (blit it). */
static int post_present(DkSurf *s, uint32_t sw, uint32_t sh, const DkImageView *out, const int rc[4])
{
    const DkShader *vs = pack_find_key(DK_POST_VS, DK_STAGE_VERT);
    const DkShader *fx = pack_find_key(DK_POST_FXAA, DK_STAGE_FRAG);
    const DkShader *easu = pack_find_key(DK_POST_EASU, DK_STAGE_FRAG);
    const DkShader *rcas = pack_find_key(DK_POST_RCAS, DK_STAGE_FRAG);
    float flip = dk_flipy() ? 1.0f : 0.0f, u[12];
    float pw = (float)s->pw, ph = (float)s->ph;
    float cas = s_pic.sharp > 0.0f ? 1.0f / (8.0f + (5.0f - 8.0f) * s_pic.sharp) : 0.0f;
    int fsr;

    pic_init();
    fsr = s_pic.fsr && easu && rcas && rc[2] > (int)sw && rc[3] > (int)sh;
    if (!vs || !fx || (!fsr && !s_pic.fxaa && cas == 0.0f))
        return 0;
    if (!fsr) {
        float v[12] = { 1.0f / pw, 1.0f / ph, ((float)sw - 0.5f) / pw, ((float)sh - 0.5f) / ph,
                        0.0f, (float)sw / pw, 0.0f, (float)sh / ph,
                        cas, s_pic.fxaa ? 1.0f : 0.0f, flip, 0.0f };
        post_pass(fx, &s->im.view, out, rc[0], rc[1], rc[2], rc[3], v);
        return 1;
    }
    {
        const DkImageView *in = &s->im.view;
        float ow = (float)rc[2], oh = (float)rc[3];
        if (s_pic.fxaa && post_img(&s_post_a, sw, sh)) {
            float v[12] = { 1.0f / pw, 1.0f / ph, ((float)sw - 0.5f) / pw, ((float)sh - 0.5f) / ph,
                            0.0f, (float)sw / pw, 0.0f, (float)sh / ph,
                            0.0f, 1.0f, flip, 0.0f };
            post_pass(fx, in, &s_post_a.view, 0, 0, (int)sw, (int)sh, v);
            in = &s_post_a.view;
        }
        if (!post_img(&s_post_b, (uint32_t)rc[2], (uint32_t)rc[3]))
            return 0;
        u[0] = (float)sw / ow; u[1] = (float)sh / oh;
        u[2] = 0.5f * (float)sw / ow - 0.5f; u[3] = 0.5f * (float)sh / oh - 0.5f;
        u[4] = (float)sw; u[5] = (float)sh; u[6] = ow; u[7] = oh;
        u[8] = 0.0f; u[9] = 0.0f; u[10] = flip; u[11] = 0.0f;
        post_pass(easu, in, &s_post_b.view, 0, 0, rc[2], rc[3], u);
        u[0] = u[1] = u[2] = u[3] = 0.0f;
        u[4] = ow; u[5] = oh; u[6] = u[7] = 0.0f;
        u[9] = 1.0f;                         /* RCAS noise removal */
        u[11] = s_pic.sharp > 0.0f ? exp2f(-2.0f * (1.0f - s_pic.sharp)) : 0.0f;
        post_pass(rcas, &s_post_b.view, out, rc[0], rc[1], rc[2], rc[3], u);
    }
    return 1;
}

/* The in-game menu's picture settings. Scaling, FXAA and sharpening take
 * the next frame; anisotropy and UI art make the samplers and textures
 * again when the menu closes (pic_dirty). */
static int s_pic_dirty;

void nv2a_dk_set_upscale(int fsr)   { pic_init(); s_pic.fsr = fsr != 0; }
void nv2a_dk_set_fxaa(int on)       { pic_init(); s_pic.fxaa = on != 0; }
void nv2a_dk_set_sharpen(float k)   { pic_init(); s_pic.sharp = k < 0.0f ? 0.0f : k > 1.0f ? 1.0f : k; }
void nv2a_dk_set_aniso(int a)
{
    pic_init();
    a = a < 1 ? 1 : a > 16 ? 16 : a;
    if (a != s_pic.aniso) { s_pic.aniso = a; s_pic_dirty = 1; }
}
/* Dynamic resolution: the lowest fraction (0 off), at once. */
void nv2a_dk_set_drs(double lowest)
{
    pic_init();
    s_drs_min = lowest <= 0.0 || lowest >= 1.0 ? 0.0 : lowest < 0.4 ? 0.4 : lowest;
    if (s_drs_k < s_drs_min || s_drs_min == 0.0)
        s_drs_k = 1.0;
}

/* MSAA samples (1 off, 2, 4): every surface made again as the menu closes. */
void nv2a_dk_set_msaa(int samples)
{
    pic_init();
    s_msaa_next = samples >= 4 ? 4 : samples >= 2 ? 2 : 1;
}

void nv2a_dk_set_ui_scale(int k)
{
    pic_init();
    k = k < 1 ? 1 : k > 3 ? 3 : k;
    if (k != s_pic.ui) { s_pic.ui = k; s_pic_dirty = 1; }
}

/* ── The port's in-game menu (src/nx_menu.c) ──────────────────────────
 *
 * Opened, the frame's flip does not return: it shows the last frame with
 * the menu over it, about 60 times a second, until the menu closes -- the
 * title waits on its GPU work meanwhile, so the game is paused. Settings
 * it changes apply here: the render scale once the menu closes (every
 * surface made again at the new size), the rest at once. */
extern int nx_menu_wanted(void) __attribute__((weak));
extern int nx_menu_frame(const uint32_t **px, int *w, int *h, int *dirty) __attribute__((weak));

static DkImg  s_menu;
static int    s_menu_w, s_menu_h;
static double s_scale_next = -1.0;

static void present(DkSurf *s, int with_menu);

void nv2a_dk_set_scale(double k)
{
    s_scale_next = k < 0.5 ? 0.5 : k > 4.0 ? 4.0 : k;
}

void nv2a_dk_set_blur(int level)
{
    s_blur_lvl = level < 0 ? 0 : level > 4 ? 4 : level;
}

void nv2a_dk_set_osd(int on)
{
    if (on && !s_osd.mem)
        s_osd_on = -1;              /* made on the next frame (RECOMP_OSD, set by the menu) */
    else
        s_osd_on = on ? 1 : 0;
}

/* Every surface and depth buffer dropped: the title's next frame makes
 * them again at the render scale now set. */
static void surfaces_drop(void)
{
    int i;
    for (i = 0; i < DK_MAX_SURF; i++)
        if (s_surf[i].im.mem) {
            garbage_add(s_surf[i].im.mem);
            garbage_add(s_surf[i].ms.mem);
            memset(&s_surf[i], 0, sizeof s_surf[i]);
        }
    for (i = 0; i < DK_MAX_DEPTH; i++)
        if (s_depth[i].im.mem) {
            garbage_add(s_depth[i].im.mem);
            memset(&s_depth[i], 0, sizeof s_depth[i]);
        }
    s_last = NULL;
    targets_forget();
}

/* The menu's picture, centred over the frame. */
static void menu_draw(const DkImageView *dst_view)
{
    DkImageRect src = { 0, 0, 0, (uint32_t)s_menu_w, (uint32_t)s_menu_h, 1 };
    DkImageRect dst = { (uint32_t)((DK_SC_W - s_menu_w) / 2), (uint32_t)((DK_SC_H - s_menu_h) / 2), 0,
                        (uint32_t)s_menu_w, (uint32_t)s_menu_h, 1 };
    if (!s_menu.mem)
        return;
    dkCmdBufBarrier(s_cb, DkBarrier_Fragments, 0);
    dkCmdBufBlitImage(s_cb, &s_menu.view, &src, dst_view, &dst, 0, 0);
}

static void menu_loop(DkSurf *shown)
{
    const uint32_t *px;
    int w, h, dirty;
    LOGE("in-game menu: open\n");
    while (nx_menu_frame && nx_menu_frame(&px, &w, &h, &dirty)) {
        if (w > 0 && h > 0 && w <= DK_SC_W && h <= DK_SC_H
            && (!s_menu.mem || w != s_menu_w || h != s_menu_h)) {
            if (s_menu.mem)
                garbage_add(s_menu.mem);
            memset(&s_menu, 0, sizeof s_menu);
            if (!img_make(&s_menu, (uint32_t)w, (uint32_t)h, 1, DkImageFormat_RGBA8_Unorm,
                          DkImageFlags_Usage2DEngine, 0))
                memset(&s_menu, 0, sizeof s_menu);
            s_menu_w = w;
            s_menu_h = h;
            dirty = 1;
        }
        if (dirty && s_menu.mem) {
            DkGpuAddr ga;
            size_t bytes = (size_t)w * (size_t)h * 4;
            void *buf = ring_alloc((uint32_t)bytes, 256, &ga);
            if (buf) {
                DkCopyBuf cb;
                DkImageRect rc = { 0, 0, 0, (uint32_t)w, (uint32_t)h, 1 };
                memcpy(buf, px, bytes);
                memset(&cb, 0, sizeof cb);
                cb.addr = ga;
                dkCmdBufCopyBufferToImage(s_cb, &cb, &s_menu.view, &rc, 0);
                dkCmdBufBarrier(s_cb, DkBarrier_Full, DkInvalidateFlags_Image);
            }
        }
        present(shown, 1);
        s_fi = (s_fi + 1) % DK_FRAMES;
        frame_begin();
    }
    if (s_scale_next > 0 && s_scale_next != s_scale) {
        LOGE("in-game menu: render scale %.2f -> %.2f\n", s_scale, s_scale_next);
        s_scale = s_scale_next;
        surfaces_drop();
    }
    s_scale_next = -1.0;
    if (s_msaa_next > 0 && s_msaa_next != s_msaa) {
        LOGE("in-game menu: MSAA %dx -> %dx\n", s_msaa, s_msaa_next);
        s_msaa = s_msaa_next;
        surfaces_drop();
    }
    s_msaa_next = -1;
    if (s_pic_dirty) {
        /* Samplers (anisotropy) and textures (UI art) made again: the GPU
         * is idle first, nothing in flight reads the old ones. */
        int i;
        s_pic_dirty = 0;
        dkQueueWaitIdle(s_queue);
        s_nsamp = 0;
        for (i = 0; i < DK_MAX_TEX; i++)
            if (s_tex[i].im.mem)
                tex_free(&s_tex[i]);
        LOGE("in-game menu: anisotropic %dx, UI art %dx\n", s_pic.aniso, s_pic.ui);
    }
    LOGE("in-game menu: closed\n");
}

/* ── Back end entry points ────────────────────────────────────────── */

static void dk_clear(const Nv2aSurface *sf, const Nv2aRenderState *rs,
                     uint32_t flags, uint32_t argb, uint32_t zstencil)
{
    DkSurf *s;
    DkDepthBuf *d;
    DkScissor sc;

    if (!ready())
        return;
    s = target(sf, rs ? rs->zeta_va : 0, &d);
    if (!s)
        return;
    if (flog_on()) {
        flog_flush();
        fprintf(stderr, "  [DKF] frame %u clear %08X (%ux%u) flags %02X argb %08X\n",
                s_frame, s->va, s->w, s->h, flags, argb);
    }
    bind_targets(s, d);
    s->gen++;
    sc.x = 0; sc.y = 0; sc.width = s->dw; sc.height = s->dh;
    if (s_regs) {
        uint32_t hz = s_regs[0x1D98 / 4], vt = s_regs[0x1D9C / 4];
        uint32_t x0 = (hz & 0xFFFF) * s->aa_sx, x1 = ((hz >> 16) + 1) * s->aa_sx;
        uint32_t y0 = (vt & 0xFFFF) * s->aa_sy, y1 = ((vt >> 16) + 1) * s->aa_sy;
        if (x1 > s->w) x1 = s->w;
        if (y1 > s->h) y1 = s->h;
        if (x1 > x0 && y1 > y0) {
            sc.x = to_stored(x0, s->dw, s->w);
            sc.y = to_stored(y0, s->dh, s->h);
            sc.width = to_stored(x1, s->dw, s->w) - sc.x;
            sc.height = to_stored(y1, s->dh, s->h) - sc.y;
        }
    }
    set_scissor(&sc);
    if (flags & 0xF0) {
        uint32_t mask = 0;
        if (flags & 0x10) mask |= DkColorMask_R;   /* NV097_CLEAR_SURFACE_R .. _A (nv2a_regs.h) */
        if (flags & 0x20) mask |= DkColorMask_G;
        if (flags & 0x40) mask |= DkColorMask_B;
        if (flags & 0x80) mask |= DkColorMask_A;
        dkCmdBufClearColorFloat(s_cb, 0, mask, byte_f(argb, 16), byte_f(argb, 8), byte_f(argb, 0),
                                byte_f(argb, 24));
    }
    if (d && (flags & 0x3)) {
        uint32_t zmax = s_regs ? zmax_of(s_regs) : 0xFFFFFFu;
        uint32_t z = zmax == 0xFFFFu ? (zstencil & 0xFFFF) : (zstencil >> 8);
        int cz = flags & 1, cs = (flags & 2) != 0;
        dkCmdBufClearDepthStencil(s_cb, cz, cz ? (float)((double)z / (double)zmax) : 1.0f,
                                  cs ? 0xFF : 0, (uint8_t)(zstencil & 0xFF));
    }
}

/* A draw that samples the surface it draws into (DK54, 2026-12-17). MC3
 * keeps the ground around the car -- tyre marks, the neon's glow on the
 * road -- in a 256x256 target and moves it along as the car drives by
 * drawing it into itself, offset. Read and written in the same draw, the
 * GPU's texture cache gave back whatever it held: the glow smeared down the
 * tyre marks as bright blue, yellow or red streaks, a different colour each
 * time (never under the OpenGL renderer). The draw now reads a copy made
 * just before it. */
static DkImg    s_fbc;
static uint32_t s_fbc_w, s_fbc_h;

static const DkImageView *feedback_copy(DkSurf *t)
{
    DkImageRect rc;
    if (!s_fbc.mem || s_fbc_w != t->pw || s_fbc_h != t->ph) {
        if (s_fbc.mem)
            garbage_add(s_fbc.mem);
        memset(&s_fbc, 0, sizeof s_fbc);
        if (!img_make(&s_fbc, t->pw, t->ph, 1, DkImageFormat_BGRA8_Unorm,
                      DkImageFlags_UsageRender | DkImageFlags_Usage2DEngine, 0)) {
            memset(&s_fbc, 0, sizeof s_fbc);
            return &t->im.view;
        }
        s_fbc_w = t->pw;
        s_fbc_h = t->ph;
    }
    rc.x = 0; rc.y = 0; rc.z = 0;
    rc.width = t->pw; rc.height = t->ph; rc.depth = 1;
    dkCmdBufBarrier(s_cb, DkBarrier_Full, 0);
    dkCmdBufBlitImage(s_cb, &t->im.view, &rc, &s_fbc.view, &rc, 0, 0);
    dkCmdBufBarrier(s_cb, DkBarrier_Full, DkInvalidateFlags_Image);
    s_rt = NULL;                         /* bound again, with its barrier */
    s_rt_depth = NULL;
    {
        static int told;
        if (!told++)
            LOGE("[surf] %08X %ux%u sampled while drawn into: read from a copy\n", t->va, t->w, t->h);
    }
    return &s_fbc.view;
}

static void dk_draw_raw(const Nv2aRawBatch *b)
{
    DkSurf *s;
    DkDepthBuf *d;
    const DkProg *p;
    Nv2aPshKey pk;
    const uint32_t *r = b->regs;
    DkPrimitive prim;
    const DkImageView *views[4];
    uint32_t skeys[4], i, n = b->index_count;
    float tscale[4][2];
    DkResHandle th[4];
    DkGpuAddr ga;
    uint64_t t0 = ns_now(), t_start = t0;

    if (!ready())
        return;
    /* The executor's own time, between our calls (pushbuffer, batches). */
    if (s_out_mark)
        s_st.ns_out += t0 - s_out_mark;
    s_out_mark = 0;
    s_regs = r;
    s_batch = b;
    s_st.draws++;
    if (!dk_prim(b->prim, &prim) || !n || !b->vertex_count)
        return;
    s = target(&b->surface, b->zeta_va, &d);
    if (!s)
        return;
    s_drew_any = 1;
    if (flog_on())
        flog_draw(b, s, d);
    psh_key(r, &pk);
    p = prog_get(b, &pk);
    if (!p || !p->vs) {
        s_st.no_prog++;
        return;
    }

    /* Room for everything the draw puts in the ring, so that no flush
     * happens between its parts. */
    {
        uint32_t need = 4 * 256 + sizeof(VsBlock) + sizeof(FsBlock) + DK_CONST_SIZE + n * 4
                      + NV2A_RAW_ATTRS * 16 + 16 * 16, a;
        for (a = 0; a < NV2A_RAW_ATTRS; a++)
            if (b->attr_present & (1u << a)) {
                uint32_t st = (b->attr_direct & (1u << a)) ? b->direct[a].stride : 0;
                need += b->vertex_count * (st > 16 ? st : 16) + 16;
            }
        if (need > DK_RING_BYTES / 2) {
            s_st.no_room++;
            return;
        }
        if (s_f->ring_off + need > DK_RING_BYTES || s_f->ndesc + 4 > DK_MAX_DESC)
            flush_midframe();
    }

    /* Textures first: uploads go before the draw. */
    {
        uint64_t tt = ns_now();
        for (i = 0; i < 4; i++)
            stage_image(r, (int)i, tscale[i], &views[i], &skeys[i]);
        {
            const DkImageView *cp = NULL;
            for (i = 0; i < 4; i++)
                if (views[i] == &s->im.view && !s->ms.mem) {
                    if (!cp)
                        cp = feedback_copy(s);
                    views[i] = cp;
                }
        }
        s_st.ns_tex += ns_now() - tt;
    }
    { uint64_t tt = ns_now(); s_st.ns_pre += tt - t0; t0 = tt; }
    bind_targets(s, d);
    s->gen++;
    apply_state(r, d != NULL);
    surface_scissor(r, s);
    {
        const DkShader *sh[2] = { p->vs, p->fs };
        dkCmdBufBindShaders(s_cb, DkStageFlag_Vertex | DkStageFlag_Fragment, sh, 2);
    }

    { uint64_t tt = ns_now(); s_st.ns_state += tt - t0; t0 = tt; }
    /* Uniforms. */
    {
        VsBlock *vb = (VsBlock *)ring_alloc(sizeof(VsBlock), DK_UNIFORM_BUF_ALIGNMENT, &ga);
        if (!vb) return;
        {
            VsBlock tmp;
            memset(&tmp, 0, sizeof tmp);
            tmp.surf[0] = 2.0f / (float)s->w;
            tmp.surf[1] = 2.0f / (float)s->h;
            tmp.surf[2] = 1.0f / (float)zmax_of(r);
            tmp.surf[3] = 0.5f - 0.5f * (float)s->w / (float)s->dw; /* see nv2a_snap */
            memcpy(tmp.m, b->composite, sizeof tmp.m);
            memcpy(tmp.vpoff, b->vp_offset, sizeof tmp.vpoff);
            tmp.aa[0] = b->aa_sx > 0 ? b->aa_sx : 1.0f;
            tmp.aa[1] = b->aa_sy > 0 ? b->aa_sy : 1.0f;
            tmp.xform = b->xform == 1 ? 1 : 0;
            nv2a_ffp_fog_uniforms(r, tmp.mv, tmp.fogplane, tmp.fog0, tmp.fog1);
            memcpy(vb, &tmp, sizeof tmp);
        }
        dkCmdBufBindUniformBuffer(s_cb, DkStage_Vertex, 0, ga, align_up(sizeof(VsBlock), 16));
    }
    {
        FsBlock tmp, *fb = (FsBlock *)ring_alloc(sizeof(FsBlock), DK_UNIFORM_BUF_ALIGNMENT, &ga);
        if (!fb) return;
        memset(&tmp, 0, sizeof tmp);
        for (i = 0; i < 4; i++) {
            tmp.tscale[i][0] = tscale[i][0];
            tmp.tscale[i][1] = tscale[i][1];
        }
        for (i = 0; i < 8; i++) {
            argb_vec4(r[0xA60 / 4 + i], tmp.c0[i]);
            argb_vec4(r[0xA80 / 4 + i], tmp.c1[i]);
        }
        argb_vec4(r[0x1E20 / 4], tmp.fc0);
        argb_vec4(r[0x1E24 / 4], tmp.fc1);
        {
            uint32_t fc = r[0x2A8 / 4];
            tmp.fog[0] = byte_f(fc, 0); tmp.fog[1] = byte_f(fc, 8);
            tmp.fog[2] = byte_f(fc, 16); tmp.fog[3] = byte_f(fc, 24);
        }
        tmp.afunc = r[0x300 / 4] && s_diag_mode != 4 ? (int32_t)r[0x33C / 4] : 0x207;
        tmp.aref = (float)(r[0x340 / 4] & 0xFF);
        blur_dim(r, b, s, s_ds.blend, s_ds.bsrc, s_ds.bdst, tmp.odim);
        memcpy(fb, &tmp, sizeof tmp);
        dkCmdBufBindUniformBuffer(s_cb, DkStage_Fragment, 1, ga, align_up(sizeof(FsBlock), 16));
    }
    {
        /* The vertex program constants (3 KB): most draws of a frame share
         * them, so the last copy in the ring is bound again while it lasts. */
        static uint8_t   last[DK_CONST_SIZE];
        static DkGpuAddr last_ga;
        static uint32_t  last_epoch = ~0u;
        if (last_epoch == s_ring_epoch && !memcmp(last, b->vp_consts, DK_CONST_SIZE)) {
            ga = last_ga;
            s_st.const_reused++;
        } else {
            void *c = ring_alloc(DK_CONST_SIZE, DK_UNIFORM_BUF_ALIGNMENT, &ga);
            if (!c) return;
            memcpy(c, b->vp_consts, DK_CONST_SIZE);
            memcpy(last, b->vp_consts, DK_CONST_SIZE);
            last_ga = ga;
            last_epoch = s_ring_epoch;
        }
        dkCmdBufBindUniformBuffer(s_cb, DkStage_Vertex, 6, ga, DK_CONST_SIZE);
    }
    if (b->xform != 2) {
        /* The fixed-function shader's texgen, texture matrices and lights
         * (gl_vsh.c's VsF): shared by most fixed-function draws, so the last
         * copy is bound again while it lasts, as the constants above. */
        static FfpBlock  last;
        static DkGpuAddr last_ga;
        static uint32_t  last_epoch = ~0u;
        FfpBlock tmp;
        ffp_block(r, &tmp);
        if (last_epoch == s_ring_epoch && !memcmp(&last, &tmp, sizeof tmp)) {
            ga = last_ga;
        } else {
            void *c = ring_alloc(sizeof(FfpBlock), DK_UNIFORM_BUF_ALIGNMENT, &ga);
            if (!c) return;
            memcpy(c, &tmp, sizeof tmp);
            last = tmp;
            last_ga = ga;
            last_epoch = s_ring_epoch;
        }
        dkCmdBufBindUniformBuffer(s_cb, DkStage_Vertex, 7, ga, align_up(sizeof(FfpBlock), 16));
    }
    { uint64_t tt = ns_now(); s_st.ns_uni += tt - t0; t0 = tt; }
    for (i = 0; i < 4; i++)
        th[i] = dkMakeTextureHandle(desc_add(s_diag_mode == 5 && s_white.mem
                                             && views[i] != &s_dummy_cube.view
                                             ? &s_white.view : views[i]),
                                    sampler_get(skeys[i]));
    dkCmdBufBindTextures(s_cb, DkStage_Fragment, 2, th, 4);

    { uint64_t tt = ns_now(); s_st.ns_th += tt - t0; t0 = tt; }
    if (!upload_vertices(b))
        return;
    { uint64_t tt = ns_now(); s_st.ns_vtx += tt - t0; t0 = tt; }
    s_st.idx_bytes += (uint64_t)n * (b->vertex_count <= 65536 ? 2 : 4);
    if (b->vertex_count <= 65536) {
        uint16_t *o = (uint16_t *)ring_alloc(n * 2, 4, &ga);
        if (!o) return;
        {
            /* Built in cached memory, copied in one go to the ring. */
            static uint16_t *tmp;
            static uint32_t cap;
            if (n > cap) {
                free(tmp);
                cap = n + 4096;
                tmp = (uint16_t *)malloc(cap * 2);
                if (!tmp) { cap = 0; return; }
            }
            for (i = 0; i < n; i++)
                tmp[i] = (uint16_t)b->indices[i];
            memcpy(o, tmp, (size_t)n * 2);
        }
        dkCmdBufBindIdxBuffer(s_cb, DkIdxFormat_Uint16, ga);
    } else {
        void *o = ring_alloc(n * 4, 4, &ga);
        if (!o) return;
        memcpy(o, b->indices, (size_t)n * 4);
        dkCmdBufBindIdxBuffer(s_cb, DkIdxFormat_Uint32, ga);
    }
    dkCmdBufDrawIndexed(s_cb, prim, n, 1, 0, 0, 0);
    s_st.drawn++;
    if (s_f->nts)
        s_f->ts_draws[s_f->nts - 1]++;
    { uint64_t tt = ns_now(); s_st.ns_idx += tt - t0; s_st.ns_draw += tt - t_start; s_out_mark = tt; }
    if (s_ev_pending) {
        s_ev_pending = 0;
        if (s_sync < 0) {
            const char *e = getenv("RECOMP_DK_SYNC");
            s_sync = e && e[0] == '1';
        }
        if (s_sync) {
            /* The GPU runs this draw now: a fault is pinned to the last event. */
            char *ev = s_ev[(s_nev - 1) % DK_EV];
            size_t at = strlen(ev);
            if (at + 9 < sizeof s_ev[0])
                memcpy(ev + at, " [drawn]", 9);
            flush_midframe();
        }
    }
}

static void dk_draw(const Nv2aSurface *s, const Nv2aBatch *b)
{
    (void)s; (void)b;                        /* draw_raw handles every batch */
}

/* ── GPU copies of textures, checked (DK56, 2026-12-17) ───────────────
 *
 * The neon under the car came out in a wrong colour, and right again as
 * soon as anything made every texture anew -- with the guest's bytes the
 * same all along (full hashes, DK55). So the image on the GPU was not what
 * was uploaded. Every frame a few small DXT images in use are read back
 * (level 0, as stored: DXT blocks are linear on the Xbox too) and compared
 * with guest memory; one that differs while the guest's bytes are still
 * those uploaded is logged and uploaded again. */
#define VRF_BYTES (256u << 10)
#define VRF_MAX 16
static DkMemBlock s_vrf_mem;
static struct { DkTex *t; DkMemBlock im; uint32_t va, bytes, off, frame, changed; } s_vrf[VRF_MAX];
static int s_nvrf, s_vrf_off = -1;
static uint32_t s_vrf_next, s_vrf_checked, s_vrf_bad;

static void tex_verify(void)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    uint32_t off = 0, k;
    int i;

    if (s_vrf_off < 0) {
        const char *e = getenv("RECOMP_DK_TEXVERIFY");
        s_vrf_off = !(e && e[0] == '1');
    }
    if (s_vrf_off)
        return;
    if (!s_vrf_mem) {
        s_vrf_mem = block_make(VRF_BYTES, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
        if (!s_vrf_mem) { s_vrf_off = 1; return; }
    }
    if (s_nvrf) {
        const uint8_t *cpu = (const uint8_t *)dkMemBlockGetCpuAddr(s_vrf_mem);
        int bad = 0, n = 0;
        if (s_frame - s_vrf[0].frame < 4)
            return;                              /* still on its way back */
        for (i = 0; i < s_nvrf; i++) {
            DkTex *t = s_vrf[i].t;
            uint32_t j;
            if (t->im.mem != s_vrf[i].im || t->va != s_vrf[i].va || t->changed_at != s_vrf[i].changed
                || t->stale || bytes_hash_full(t->va, t->chain) != t->scrub)
                continue;                        /* made again, or the guest changed it */
            n++;
            if (!memcmp(cpu + s_vrf[i].off, mem + t->va, s_vrf[i].bytes))
                continue;
            bad++;
            for (j = 0; j < s_vrf[i].bytes && cpu[s_vrf[i].off + j] == mem[t->va + j]; j++) { }
            if (s_vrf_bad++ < 40)
                LOGE("[texverify] %08X format %02X %ux%u levels %u: the GPU's copy differs from "
                     "byte %u of %u, %u frames after its upload: uploaded again\n",
                     t->va, t->color, t->w, t->h, t->levels, j, s_vrf[i].bytes,
                     s_vrf[i].frame - t->changed_at);
            t->stale = 1;
        }
        s_vrf_checked += (uint32_t)n;
        s_nvrf = 0;
        if (s_vrf_checked == (uint32_t)n && n >= 4 && bad == n) {
            /* Every one differs: the read-back layout is not the guest's,
             * the check would only re-upload all the time. */
            LOGE("[texverify] read-back layout differs from the guest's: check off\n");
            s_vrf_off = 1;
        }
    }
    for (k = 0; k < DK_MAX_TEX && s_nvrf < VRF_MAX; k++) {
        DkTex *t = &s_tex[(s_vrf_next + k) % DK_MAX_TEX];
        uint32_t bytes;
        DkImageView v;
        DkImageRect rc;
        DkCopyBuf cb;
        if (!t->im.mem || t->stale || t->face || t->up > 1 || t->pitch
            || (t->color != 0x0C && t->color != 0x0E && t->color != 0x0F)
            || t->fmt == DkImageFormat_BGRA8_Unorm                /* decoded (DK58) */
            || s_frame - t->used > 2 || t->w < 4 || t->h < 4)
            continue;
        bytes = tex_bytes(t->color, t->w, t->h, 0);
        if (bytes > 65536 || off + bytes > VRF_BYTES)
            continue;
        if (!s_nvrf)
            dkCmdBufBarrier(s_cb, DkBarrier_Full, 0);
        v = t->im.view;
        if (t->levels > 1) {
            v.mipLevelOffset = 0;
            v.mipLevelCount = 1;
        }
        rc.x = 0; rc.y = 0; rc.z = 0; rc.width = t->w; rc.height = t->h; rc.depth = 1;
        memset(&cb, 0, sizeof cb);
        cb.addr = dkMemBlockGetGpuAddr(s_vrf_mem) + off;
        dkCmdBufCopyImageToBuffer(s_cb, &v, &rc, &cb, 0);
        s_vrf[s_nvrf].t = t;
        s_vrf[s_nvrf].im = t->im.mem;
        s_vrf[s_nvrf].va = t->va;
        s_vrf[s_nvrf].bytes = bytes;
        s_vrf[s_nvrf].off = off;
        s_vrf[s_nvrf].frame = s_frame;
        s_vrf[s_nvrf].changed = t->changed_at;
        s_nvrf++;
        off += (bytes + 255u) & ~255u;
    }
    s_vrf_next = (s_vrf_next + k) % DK_MAX_TEX;
    if (s_nvrf)
        dkCmdBufBarrier(s_cb, DkBarrier_Full, 0);
}

/* The 2D engine's blit between two surfaces the renderer holds (DK56; it
 * did nothing before). The executor has already copied guest memory, which
 * is all a texture read from memory needs; as nv2a_gl.c's gl_blit. */
static void dk_blit_surfaces(const Nv2aBlit *b)
{
    DkSurf *src, *dst;
    uint32_t sw, sh, dw, dh;
    DkImageRect a, c;
    if (!ready())
        return;
    src = surf_find(b->src_va);
    dst = surf_find(b->dst_va);
    if (!src || !dst || src == dst)
        return;
    sw = b->sx < src->w ? src->w - b->sx : 0;
    sh = b->sy < src->h ? src->h - b->sy : 0;
    dw = b->dx < dst->w ? dst->w - b->dx : 0;
    dh = b->dy < dst->h ? dst->h - b->dy : 0;
    if (sw > b->w) sw = b->w;
    if (sh > b->h) sh = b->h;
    if (dw > sw) dw = sw;
    if (dh > sh) dh = sh;
    if (!dw || !dh)
        return;
    surf_resolve(src);
    a.x = to_stored(b->sx, src->pw, src->w); a.y = to_stored(b->sy, src->ph, src->h); a.z = 0;
    a.width = to_stored(b->sx + dw, src->pw, src->w) - a.x;
    a.height = to_stored(b->sy + dh, src->ph, src->h) - a.y;
    a.depth = 1;
    c.x = to_stored(b->dx, dst->pw, dst->w); c.y = to_stored(b->dy, dst->ph, dst->h); c.z = 0;
    c.width = to_stored(b->dx + dw, dst->pw, dst->w) - c.x;
    c.height = to_stored(b->dy + dh, dst->ph, dst->h) - c.y;
    c.depth = 1;
    if (!a.width || !a.height || !c.width || !c.height
        || a.x + a.width > src->pw || a.y + a.height > src->ph
        || c.x + c.width > dst->pw || c.y + c.height > dst->ph)
        return;
    dkCmdBufBarrier(s_cb, DkBarrier_Full, 0);
    dkCmdBufBlitImage(s_cb, &src->im.view, &a, &dst->im.view, &c, 0, 0);
    dkCmdBufBarrier(s_cb, DkBarrier_Full, DkInvalidateFlags_Image);
    s_rt = NULL;
    s_rt_depth = NULL;
    dst->gen++;
    if (dst->vw_frame != s_frame || dst->vw < src->vw)
        dst->vw = src->vw;
    dst->vw_frame = s_frame;
}

static void dk_blit(const Nv2aBlit *b)
{
    dk_blit_surfaces(b);
    if (flog_on()) {
        flog_flush();
        fprintf(stderr, "  [DKF] frame %u blit %08X (%u,%u) -> %08X (%u,%u) %ux%u fmt %u%s%s\n",
                s_frame, b->src_va, b->sx, b->sy, b->dst_va, b->dx, b->dy, b->w, b->h, b->format,
                surf_find(b->src_va) ? " src=rt" : "", surf_find(b->dst_va) ? " dst=rt" : "");
    }
    /* milestone 3 */
}

static void dk_flip(void)
{
    DkSurf *s = s_last;

    if (!ready())
        return;
    clocks_keep();
    if (hd_pack_init())
        hd_drain();
    if (switch_launcher_wanted && switch_launcher_wanted()) {
        /* Back to the launcher: the screen goes back to the system, and
         * this thread waits to be paused (src/switch_nx.c). */
        dkQueueWaitIdle(s_queue);
        dkSwapchainDestroy(s_swapchain);
        s_swapchain = NULL;
        dkQueueDestroy(s_queue);
        dkDeviceDestroy(s_dev);
        if (switch_launcher_parked)
            switch_launcher_parked();
        for (;;)
            svcSleepThread(1000000000ll);
    }
    uint64_t t_flip = ns_now();
    if (s_out_mark)
        s_st.ns_out += t_flip - s_out_mark;
    uint32_t dump_frame = s_frame;
    guard_check();
    if (flog_on()) {
        flog_flush();
        fprintf(stderr, "  [DKF] frame %u flip: shows %08X (%ux%u)\n", s_frame,
                s ? s->va : 0, s ? s->w : 0, s ? s->h : 0);
        if (s)
            dump_want(s->va);
        dump_record();
    }
    if (s_texcheck > 0) {
        uint64_t t0 = armTicksToNs(armGetSystemTick());
        tex_scrub();
        s_st.ns_tex += armTicksToNs(armGetSystemTick()) - t0;
    }
    s_frame++;
    diag_tick();

    tex_verify();
    gpu_check("before the present");
    present(s, 0);
    dump_write(dump_frame);

    s_fi = (s_fi + 1) % DK_FRAMES;
    {
        uint64_t tf = ns_now();
        frame_begin();
        s_out_mark = ns_now();
        s_st.ns_fence += s_out_mark - tf;
        s_st.ns_flip += s_out_mark - t_flip;
    }
    if (nx_menu_wanted && nx_menu_wanted()) {
        menu_loop(s);
        s_out_mark = ns_now();
    }
}

/* The shown surface (and the stats line, and the menu) into the next
 * swapchain image, submitted and presented. */
static void present(DkSurf *s, int with_menu)
{
    int slot;
    slot = dkQueueAcquireImage(s_queue, s_swapchain);
    if (s_f->ts_mem)
        dkCmdBufReportCounter(s_cb, DkCounter_Timestamp, dkMemBlockGetGpuAddr(s_f->ts_mem) + 16);
    if (s && s_drew_any)
        surf_resolve(s);
    dkCmdBufBarrier(s_cb, DkBarrier_Fragments, DkInvalidateFlags_Image);
    dkCmdBufBindRenderTarget(s_cb, &s_sc_view[slot], NULL);
    s_ms_cur = -1;
    ms_bind(1);
    {
        DkScissor sc = { 0, 0, DK_SC_W, DK_SC_H };
        DkViewport vp = { 0, 0, DK_SC_W, DK_SC_H, 0.0f, 1.0f };
        dkCmdBufSetViewports(s_cb, 0, &vp, 1);
        dkCmdBufSetScissors(s_cb, 0, &sc, 1);
    }
    dkCmdBufClearColorFloat(s_cb, 0, DkColorMask_RGBA, 0.0f, 0.0f, 0.0f, 1.0f);
    targets_forget();
    if (s && s_drew_any) {
        uint32_t vw = s->vw ? s->vw : s->w;
        int rc[4];
        DkImageRect src, dst;
        nv2a_present_rect((float)vw / (float)s->aa_sx, (float)s->h / (float)s->aa_sy,
                          DK_SC_W, DK_SC_H, rc);
        src.x = 0; src.y = 0; src.z = 0;
        src.width = (uint32_t)((uint64_t)(s->dw ? s->dw : s->pw) * vw / s->w);
        src.height = s->dh ? s->dh : s->ph;
        src.depth = 1;
        dst.x = (uint32_t)rc[0]; dst.y = (uint32_t)rc[1]; dst.z = 0;
        dst.width = (uint32_t)rc[2]; dst.height = (uint32_t)rc[3]; dst.depth = 1;
        if (!post_present(s, src.width, src.height, &s_sc_view[slot], rc)) {
            dkCmdBufBarrier(s_cb, DkBarrier_Fragments, 0);
            dkCmdBufBlitImage(s_cb, &s->im.view, &src, &s_sc_view[slot], &dst, DkBlitFlag_FilterLinear, 0);
        }
        /* the passes leave the swapchain image bound for the stats and the menu */
        dkCmdBufBindRenderTarget(s_cb, &s_sc_view[slot], NULL);
    }
    osd_draw(&s_sc_view[slot]);
    if (with_menu)
        menu_draw(&s_sc_view[slot]);
    dkCmdBufBarrier(s_cb, DkBarrier_Fragments, 0);
    if (s_f->ts_mem) {
        dkCmdBufReportCounter(s_cb, DkCounter_Timestamp, dkMemBlockGetGpuAddr(s_f->ts_mem) + 32);
        s_f->ts_valid = 1;
    }
    submit_list("before the frame's submit");
    dkQueueSignalFence(s_queue, &s_f->fence, false);
    s_f->submitted = 1;
    dkQueuePresentImage(s_queue, s_swapchain, slot);
}

static void dk_prepare(void)
{
    ready();
}

static const Nv2aBackend s_backend = {
    dk_clear,
    dk_draw,
    dk_flip,
    dk_draw_raw,
    NV2A_BACKEND_RAW_DIRECT,
    dk_prepare,
    dk_blit,
};

void nv2a_dk_install(void)
{
    nv2a_backend_register(&s_backend);
    fprintf(stderr, "[BOOT] NV2A deko3d renderer registered\n");
}

/* ── What the game calls on the GL renderer ───────────────────────── */

uint32_t nv2a_gl_frame_count(void) { return s_frame; }
uint32_t nv2a_gl_program_count(void) { return s_nprog; }
uint64_t nv2a_gl_texture_bytes(void) { return s_tex_bytes; }
void nv2a_gl_prewarm_start(void) { }
void nv2a_gl_fill_hold(int delta) { (void)delta; }
void nv2a_gl_fill_freeze(int delta) { (void)delta; }

/* The renderer runs on the executor's thread: no queue to report. */
void nv2a_gl_queue_stats(double secs, int *gl_idle_pct, int *exec_wait_pct)
{
    (void)secs;
    *gl_idle_pct = 0;
    *exec_wait_pct = 0;
}

extern uint64_t nv2a_raw_prep_ns, nv2a_raw_cull_ns, nv2a_raw_culled, nv2a_raw_batches;
extern uint64_t nv2a_exec_trap_ns, nv2a_exec_traps, nv2a_exec_stall_ns, nv2a_exec_fbwin_ns;
extern uint32_t nv2a_exec_mwords[0x800][2];
extern uint64_t nv2a_exec_scan_ns, nv2a_exec_tick_ns, nv2a_exec_pause_ns, nv2a_exec_loops;

/* The executor's thread, per frame: where its time went (nv2a_pb_exec.c,
 * xbox_memory_layout.c). The walk holds the renderer's own time (draw path,
 * flip) and what is left of it is decoding methods and the executor's state. */
static void exec_split(uint32_t frames)
{
    double f = (double)frames, walk = nv2a_exec_scan_ns / 1e6 / f;
    double rend = (s_st.ns_draw + s_st.ns_flip) / 1e6 / f;
    double prep = nv2a_raw_prep_ns / 1e6 / f, trap = nv2a_exec_trap_ns / 1e6 / f;
    double stall = nv2a_exec_stall_ns / 1e6 / f, win = nv2a_exec_fbwin_ns / 1e6 / f;
    LOGE("[perf] executor thread, ms/frame: pushbuffer walk %.2f = renderer %.2f + batch "
         "preparation %.2f + traps %.2f (%.1f/frame, waiting on the driver) + flip stall %.2f "
         "+ framebuffer window %.2f + the rest (method decoding, state) %.2f; hardware ticks %.2f "
         "(%.0f loops/frame); idle %.2f\n",
         walk, rend, prep, trap, (double)nv2a_exec_traps / f, stall, win,
         walk - rend - prep - trap - stall - win, nv2a_exec_tick_ns / 1e6 / f,
         (double)nv2a_exec_loops / f, nv2a_exec_pause_ns / 1e6 / f);
    nv2a_exec_trap_ns = nv2a_exec_traps = nv2a_exec_stall_ns = nv2a_exec_fbwin_ns = 0;
    nv2a_exec_scan_ns = nv2a_exec_tick_ns = nv2a_exec_pause_ns = nv2a_exec_loops = 0;
    {
        /* The methods the walk decodes most, words a frame: what the rest
         * is made of (nv2a_exec_mwords: one-by-one / in bulk). */
        uint32_t top[12], k, j, m;
        char line[768];
        size_t at = 0;
        for (k = 0; k < 12; k++) {
            uint64_t best = 0;
            top[k] = 0xFFFFFFFFu;
            for (m = 0; m < 0x800; m++) {
                uint64_t c = nv2a_exec_mwords[m][0] + nv2a_exec_mwords[m][1];
                for (j = 0; j < k && top[j] != m; j++) { }
                if (j == k && c > best) { best = c; top[k] = m; }
            }
            if (top[k] == 0xFFFFFFFFu)
                break;
            at += (size_t)snprintf(line + at, sizeof line - at, " %04X %.0f+%.0f;", top[k] * 4,
                                   nv2a_exec_mwords[top[k]][0] / f, nv2a_exec_mwords[top[k]][1] / f);
            if (at >= sizeof line) break;
        }
        LOGE("[perf] methods, words/frame (one by one + in bulk):%s\n", line);
        memset(nv2a_exec_mwords, 0, sizeof nv2a_exec_mwords);
    }
}

void nv2a_gl_prof_stats(double secs, char *out, size_t n)
{
    static uint32_t last_frame;
    uint32_t frames = s_frame - last_frame;
    (void)secs;
    if (!frames) frames = 1;
    exec_split(frames);          /* before nv2a_raw_prep_ns is reset below */
    if (n) {
        size_t k;
        snprintf(out, n, "(executor: batch preparation %.2f ms/frame, of it the CPU cull %.2f; "
                 "%.0f batches/frame, %.0f culled) ",
                 nv2a_raw_prep_ns / 1e6 / frames, nv2a_raw_cull_ns / 1e6 / frames,
                 (double)nv2a_raw_batches / frames, (double)nv2a_raw_culled / frames);
        nv2a_raw_prep_ns = nv2a_raw_cull_ns = nv2a_raw_culled = nv2a_raw_batches = 0;
        k = strlen(out);
        out += k;
        n -= k;
    }
    if (n)
        snprintf(out, n,
                 "deko3d: %.0f draws/frame (%.0f drawn, %.0f without a packed program, %llu too big), "
                 "draw path %.2f ms/frame (textures %.2f, %.0f KB hashed in full, %u stale found by the scrub), "
                 "%.1f texture uploads/frame (%.0f KB), "
                 "%llu mid-frame flushes, %llu extra command blocks, %u programs (%u missing from the pack); "
                 "per frame ms: before %.2f, state %.2f, uniforms %.2f (constants reused %.0f), texture handles %.2f, "
                 "vertices %.2f (%.0f KB, %.0f converted), indices+draw %.2f (%.0f KB); flip %.2f "
                 "(of it waiting for the GPU %.2f); executor outside the renderer %.2f; "
                 "GPU %.2f ms/frame (of it presenting %.2f), %.1f textures/frame made with mips",
                 (double)s_st.draws / frames, (double)s_st.drawn / frames,
                 (double)s_st.no_prog / frames, (unsigned long long)s_st.no_room,
                 s_st.ns_draw / 1e6 / frames, s_st.ns_tex / 1e6 / frames,
                 s_st.hashed / 1024.0 / frames, s_st.scrub_stale,
                 (double)s_st.texs / frames, s_st.tex_bytes / 1024.0 / frames,
                 (unsigned long long)s_st.flushes, (unsigned long long)s_st.cmd_extra,
                 s_nprog, s_prog_missing,
                 s_st.ns_pre / 1e6 / frames, s_st.ns_state / 1e6 / frames, s_st.ns_uni / 1e6 / frames,
                 (double)s_st.const_reused / frames,
                 s_st.ns_th / 1e6 / frames, s_st.ns_vtx / 1e6 / frames, s_st.vtx_bytes / 1024.0 / frames,
                 (double)s_st.conv_verts / frames, s_st.ns_idx / 1e6 / frames,
                 s_st.idx_bytes / 1024.0 / frames, s_st.ns_flip / 1e6 / frames,
                 s_st.ns_fence / 1e6 / frames, s_st.ns_out / 1e6 / frames,
                 s_st.gpu_frames ? s_st.gpu_ns / 1e6 / s_st.gpu_frames : 0.0,
                 s_st.gpu_frames ? s_st.gpu_post_ns / 1e6 / s_st.gpu_frames : 0.0,
                 (double)s_st.mip_texs / frames);
    if (s_st.gpu_frames) {
        /* the targets that took the most GPU time, per frame */
        char line[900];
        size_t k = 0;
        int i, j, shown;
        double gf = (double)s_st.gpu_frames;
        k += (size_t)snprintf(line + k, sizeof line - k, "GPU per target, ms/frame (draws/frame, binds/frame):");
        for (shown = 0; shown < 12; shown++) {
            int best = -1;
            for (i = 0; i < DK_TT; i++)
                if (s_tt[i].binds && (best < 0 || s_tt[i].ns > s_tt[best].ns))
                    best = i;
            if (best < 0 || k >= sizeof line - 64)
                break;
            k += (size_t)snprintf(line + k, sizeof line - k, " %08X%s %ux%u %.2f (%.0f, %.1f);",
                                  s_tt[best].key & ~1u, (s_tt[best].key & 1) ? "+z" : "",
                                  s_tt[best].w, s_tt[best].h, s_tt[best].ns / 1e6 / gf,
                                  s_tt[best].draws / gf, s_tt[best].binds / gf);
            s_tt[best].binds = 0;
        }
        LOGE("[perf] %s\n", line);
        (void)j;
    }
    memset(s_tt, 0, sizeof s_tt);
    if (s_hd_asked || s_hd_up)
        LOGE("[perf] HD pack: %u replacements asked, %u uploaded so far\n", s_hd_asked, s_hd_up);
    if (s_drs_n) {
        LOGE("[perf] dynamic resolution: %.0f%% of the render scale on average (lowest %.0f%%, "
             "budget %.1f ms of GPU), MSAA %dx\n", (double)s_drs_sum / (double)s_drs_n,
             s_drs_min * 100.0, s_drs_budget, s_msaa);
        s_drs_sum = s_drs_n = 0;
    }
    LOGE("[perf] memory: %llu MB free, textures %llu MB, %u textures refused for room\n",
         (unsigned long long)(mem_free() >> 20), (unsigned long long)(s_tex_bytes >> 20), s_mem_refused);
    if (clk_init()) {
        /* the clocks the console runs at (sys-clk or RECOMP_CLOCKS set them) */
        u32 c = 0, g = 0, m = 0;
        clkrstGetClockRate(&s_clk_cpu, &c);
        clkrstGetClockRate(&s_clk_gpu, &g);
        clkrstGetClockRate(&s_clk_emc, &m);
        LOGE("[perf] clocks: CPU %u MHz, GPU %u MHz, memory %u MHz (%s, port's clocks %s)\n",
             c / 1000000, g / 1000000, m / 1000000,
             appletGetOperationMode() == AppletOperationMode_Console ? "docked" : "handheld",
             s_clk_mode > 0 ? "on" : "off");
    }
    last_frame = s_frame;
    memset(&s_st, 0, sizeof s_st);
}
