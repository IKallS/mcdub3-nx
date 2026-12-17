/*
 * switch_nx.c -- Nintendo Switch (Horizon / libnx) boot glue.
 *
 *   log       nxlink to the PC when launched with `nxlink -s`, otherwise
 *             sdmc:/switch/<MC3_SD_DIR>/<MC3_APP>_log.txt (the run before
 *             it: <MC3_APP>_log_prev.txt)
 *   settings  sdmc:/switch/<MC3_SD_DIR>/<MC3_APP>_env.txt, KEY=VALUE per line,
 *             '#' starts a comment; applied with setenv before boot, so every
 *             RECOMP_* / MC3_* switch works on the console without a rebuild
 *   crashes   CPU exception handler: host PC as an ELF offset (for
 *             aarch64-none-elf-addr2line) plus the guest state
 *   errors    switch_error_dialog(): the system error applet
 *
 * Kept apart from main.c because <switch.h> and the runtime's Win32 vocabulary
 * collide. Only built for the Switch.
 *
 * The log goes through memory: a line-buffered SD file made every line a
 * card write, and the runtime logs thousands at boot (file opens, reads,
 * NV2A) -- MC3 sat on a black screen for ~15 s before its first frame
 * (2026-10-16). Now stdout and stderr write into a "log:" device, a 4 MB
 * ring in RAM, and a writer thread empties it onto the card in blocks every
 * 200 ms (sooner when half full). A crash or exit drains it synchronously.
 * (The approach nfsu2-sw measured; this is our own implementation.)
 */
#include <switch.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdalign.h>
#include <sys/iosupport.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#ifndef MC3_APP
#  define MC3_APP "mcdub3"
#endif
#ifndef MC3_SD_DIR
#  define MC3_SD_DIR "mcdub3-nx"
#endif
#define APP_DIR "sdmc:/switch/" MC3_SD_DIR

void print_guest_state(void);   /* main.c */
extern char __start__[];        /* libnx: the ELF's load address */

static int s_nxlink_fd = -1;
static int s_sockets;

/* ------------------------------------------------------------------ */
/* The thread pointer in TPIDR_EL0 (CMakeLists.txt, MC3_GEN_TP_EL0)    */
/* ------------------------------------------------------------------ */
/* The lifted code is built with -mtp=el0: a guest register is read through
 * TPIDR_EL0, not through __aarch64_read_tp (libnx's, TPIDRRO_EL0). Horizon
 * keeps TPIDR_EL0 per thread and starts it at 0, and libnx leaves it alone:
 * every thread gets the pointer libnx gave it, before anything of its own
 * runs -- the main thread at start, the rest through threadCreate (linked
 * with --wrap, so libnx's pthreads come through here too). */
#ifdef MC3_TP_EL0
extern void *__aarch64_read_tp(void);

static inline void tp_el0_set(void)
{
    void *tp = __aarch64_read_tp();
    __asm__ volatile("msr tpidr_el0, %0" : : "r"(tp));
}

__attribute__((constructor(101))) static void tp_el0_main(void)
{
    tp_el0_set();
}

typedef struct { ThreadFunc entry; void *arg; } TpStart;

static void tp_el0_entry(void *p)
{
    TpStart s = *(TpStart *)p;
    free(p);
    tp_el0_set();
    s.entry(s.arg);
}

Result __real_threadCreate(Thread *t, ThreadFunc entry, void *arg, void *stack_mem,
                           size_t stack_sz, int prio, int cpuid);

Result __wrap_threadCreate(Thread *t, ThreadFunc entry, void *arg, void *stack_mem,
                           size_t stack_sz, int prio, int cpuid)
{
    TpStart *s = (TpStart *)malloc(sizeof *s);
    Result rc;
    if (!s)
        return __real_threadCreate(t, entry, arg, stack_mem, stack_sz, prio, cpuid);
    s->entry = entry;
    s->arg = arg;
    rc = __real_threadCreate(t, tp_el0_entry, s, stack_mem, stack_sz, prio, cpuid);
    if (R_FAILED(rc))
        free(s);
    return rc;
}
#endif

/* ------------------------------------------------------------------ */
/* Log                                                                 */
/* ------------------------------------------------------------------ */

/* The RAM ring: written by any thread (memcpy under a mutex), emptied by
 * the writer thread. head - tail bytes are waiting; both only grow. */
#define LOG_RING (4u << 20)
static char       s_ring[LOG_RING];
static u64        s_head, s_tail;
static Mutex      s_ring_lock;          /* head, and the ring contents */
static Mutex      s_file_lock;          /* the SD file and tail */
static CondVar    s_ring_cv;
static int        s_log_fd = -1;
static Thread     s_writer;
static volatile int s_writer_on;

/* Write what is waiting to the card. Under s_file_lock only: s_head is read
 * under the ring lock, the copy out happens without it (the writer is the
 * only one advancing s_tail, and producers never pass it). */
/* RECOMP_LOG_UDP=<pc ip>:<port>: every block the writer drains also goes
 * to the PC as UDP datagrams, to follow a run live (2026-12-13). Read once
 * the settings are in the environment; the card file is still complete
 * (datagrams lost in a burst are only lost to the live view). */
static int s_udp_fd = -1, s_udp_tries;
static struct sockaddr_in s_udp_to;

static void log_udp_setup(void)
{
    const char *e;
    char host[64], *colon;
    if (s_udp_fd >= 0 || !s_sockets || s_udp_tries > 50)
        return;
    s_udp_tries++;
    e = getenv("RECOMP_LOG_UDP");
    if (!e || !*e)
        return;
    snprintf(host, sizeof host, "%s", e);
    colon = strchr(host, ':');
    memset(&s_udp_to, 0, sizeof s_udp_to);
    s_udp_to.sin_family = AF_INET;
    s_udp_to.sin_port = htons(colon ? (u16)atoi(colon + 1) : 28771);
    if (colon) *colon = 0;
    if (inet_pton(AF_INET, host, &s_udp_to.sin_addr) != 1) {
        s_udp_tries = 99;
        return;
    }
    s_udp_fd = socket(AF_INET, SOCK_DGRAM, 0);
    s_udp_tries = 99;
}

static void log_udp_send(const char *p, size_t n)
{
    while (s_udp_fd >= 0 && n) {
        size_t k = n > 1400 ? 1400 : n;
        sendto(s_udp_fd, p, k, MSG_DONTWAIT, (struct sockaddr *)&s_udp_to, sizeof s_udp_to);
        p += k;
        n -= k;
    }
}

static void log_drain(void)
{
    u64 head, tail;
    log_udp_setup();
    mutexLock(&s_file_lock);
    mutexLock(&s_ring_lock);
    head = s_head;
    mutexUnlock(&s_ring_lock);
    tail = s_tail;
    while (tail < head) {
        u64 at = tail % LOG_RING, n = head - tail;
        if (n > LOG_RING - at) n = LOG_RING - at;
        if (s_log_fd >= 0 && write(s_log_fd, s_ring + at, (size_t)n) < 0)
            break;
        log_udp_send(s_ring + at, (size_t)n);
        tail += n;
    }
    mutexLock(&s_ring_lock);
    s_tail = tail;
    condvarWakeAll(&s_ring_cv);         /* room for a producer that waits */
    mutexUnlock(&s_ring_lock);
    mutexUnlock(&s_file_lock);
}

static void log_writer(void *arg)
{
    (void)arg;
    while (s_writer_on) {
        mutexLock(&s_ring_lock);
        if (s_head - s_tail < LOG_RING / 2)
            condvarWaitTimeout(&s_ring_cv, &s_ring_lock, 200000000ull);   /* 200 ms */
        mutexUnlock(&s_ring_lock);
        log_drain();
    }
}

static void ring_put(const char *ptr, size_t len)
{
    size_t done = 0;
    while (done < len) {
        size_t n;
        mutexLock(&s_ring_lock);
        if (s_head - s_tail >= LOG_RING) {    /* full: empty it here */
            mutexUnlock(&s_ring_lock);
            log_drain();
            continue;
        }
        n = LOG_RING - (size_t)(s_head - s_tail);
        if (n > len - done) n = len - done;
        {
            u64 at = s_head % LOG_RING;
            size_t first = n < LOG_RING - at ? n : (size_t)(LOG_RING - at);
            memcpy(s_ring + at, ptr + done, first);
            memcpy(s_ring, ptr + done + first, n - first);
        }
        s_head += n;
        if (s_head - s_tail >= LOG_RING / 2)
            condvarWakeOne(&s_ring_cv);
        mutexUnlock(&s_ring_lock);
        done += n;
    }
}

/* Each line starts with the seconds since start-up, "[  4.512] ", so a log
 * says where boot time goes (MC3's black screen before the first logo,
 * 2026-10-18). MC3_LOG_TIME=0 leaves lines bare. Line starts are tracked
 * across threads; a line two threads interleave gets one stamp. */
static u64          s_t0;
static volatile int s_bol = 1;

static ssize_t log_write_r(struct _reent *r, void *fd, const char *ptr, size_t len)
{
    static int on = -1;
    size_t i = 0;
    (void)r; (void)fd;
    if (on < 0) {
        const char *e = getenv("MC3_LOG_TIME");
        on = !(e && e[0] == '0');
    }
    if (!on) {
        ring_put(ptr, len);
        return (ssize_t)len;
    }
    while (i < len) {
        const char *nl = memchr(ptr + i, '\n', len - i);
        size_t n = nl ? (size_t)(nl - (ptr + i)) + 1 : len - i;
        if (s_bol) {
            char stamp[24];
            u64 ns = armTicksToNs(armGetSystemTick() - s_t0);
            int k = snprintf(stamp, sizeof stamp, "[%3u.%03u] ",
                             (unsigned)(ns / 1000000000ull), (unsigned)(ns / 1000000ull % 1000));
            ring_put(stamp, (size_t)k);
        }
        ring_put(ptr + i, n);
        s_bol = nl != NULL;
        i += n;
    }
    return (ssize_t)len;
}

static int log_open_r(struct _reent *r, void *file, const char *path, int flags, int mode)
{
    (void)r; (void)file; (void)path; (void)flags; (void)mode;
    return 0;
}

static int log_close_r(struct _reent *r, void *fd)
{
    (void)r; (void)fd;
    return 0;
}

static const devoptab_t s_log_dev = {
    .name       = "log",
    .structSize = sizeof(int),
    .open_r     = log_open_r,
    .close_r    = log_close_r,
    .write_r    = log_write_r,
};

static void log_open(void)
{
    if (R_SUCCEEDED(socketInitializeDefault())) {
        s_sockets = 1;
        s_nxlink_fd = nxlinkStdio();       /* -1 unless launched by nxlink */
    }
    if (s_nxlink_fd >= 0)
        return;

    s_t0 = armGetSystemTick();
    mkdir(APP_DIR, 0777);
    /* The last run's log survives one more start: a hang reported after
     * the game was started again (2026-10-24) was gone otherwise. */
    remove(APP_DIR "/" MC3_APP "_log_prev.txt");
    rename(APP_DIR "/" MC3_APP "_log.txt", APP_DIR "/" MC3_APP "_log_prev.txt");
    s_log_fd = open(APP_DIR "/" MC3_APP "_log.txt", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (s_log_fd < 0)
        return;
    mutexInit(&s_ring_lock);
    mutexInit(&s_file_lock);
    condvarInit(&s_ring_cv);
    if (AddDevice(&s_log_dev) < 0 || !freopen("log:", "w", stdout)
            || !freopen("log:", "w", stderr)) {
        /* No device: the old way, a line-buffered file. */
        close(s_log_fd);
        s_log_fd = -1;
        if (freopen(APP_DIR "/" MC3_APP "_log.txt", "w", stdout))
            dup2(fileno(stdout), fileno(stderr));
        setvbuf(stdout, NULL, _IOLBF, 0);
        setvbuf(stderr, NULL, _IOLBF, 0);
        return;
    }
    /* Unbuffered into the device: each printf is one memcpy into the ring. */
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    s_writer_on = 1;
    /* Core 2, low priority: off the game's cores, never ahead of them --
     * except in a measuring run (MC3_PERF): a hang in a race (2026-10-25)
     * left no line at all, not even the perf thread's, so the log has to
     * keep going while something spins above priority 59 (the interrupt
     * and APU threads run at 0x2C). The writer sleeps between 200 ms
     * blocks, so 0x28 costs the game little. */
    if (R_FAILED(threadCreate(&s_writer, log_writer, NULL, NULL, 0x4000,
                              getenv("MC3_PERF") ? 0x28 : 0x3B, 2))
            || R_FAILED(threadStart(&s_writer)))
        s_writer_on = 0;                /* still works: full ring drains inline */
}

/* The calling thread above the interrupt and APU threads (0x2C), for the
 * diagnostics that must keep running through a hang (MC3_PERF's report). */
void switch_raise_thread(void)
{
    svcSetThreadPriority(CUR_THREAD_HANDLE, 0x28);
}

/* The crash path: the faulting thread may hold a log lock, so no locks --
 * write what the ring holds, best effort, and let the process die. */
static void log_flush_crash(void)
{
    u64 tail = s_tail, head = s_head;
    if (s_log_fd < 0)
        return;
    while (tail < head) {
        u64 at = tail % LOG_RING, n = head - tail;
        if (n > LOG_RING - at) n = LOG_RING - at;
        if (write(s_log_fd, s_ring + at, (size_t)n) < 0)
            break;
        tail += n;
    }
}

/* Whatever is in the ring, onto the card now (exit). */
static void log_flush(void)
{
    fflush(stdout);
    fflush(stderr);
    if (s_log_fd >= 0)
        log_drain();
}

/* ------------------------------------------------------------------ */
/* Settings file                                                       */
/* ------------------------------------------------------------------ */

void nx_menu_boot(void);             /* src/nx_menu.c */

static void env_file_apply(void)
{
    char line[512];
    FILE *f = fopen(APP_DIR "/" MC3_APP "_env.txt", "r");

    if (!f)
        return;
    while (fgets(line, sizeof line, f)) {
        char *key = line, *eq, *end;

        while (*key == ' ' || *key == '\t')
            key++;
        if (*key == '#' || *key == '\n' || *key == '\r' || !*key)
            continue;
        if (!(eq = strchr(key, '=')))
            continue;
        *eq = '\0';
        end = eq + 1 + strcspn(eq + 1, "\r\n");
        *end = '\0';
        setenv(key, eq + 1, 1);
        printf("[switch] %s=%s\n", key, eq + 1);
    }
    fclose(f);
}

/* ------------------------------------------------------------------ */
/* CPU exceptions                                                      */
/* ------------------------------------------------------------------ */

/* libnx runs __libnx_exception_handler on this stack when a thread faults
 * (requires both symbols). Unaligned atomics (0x103) are the classic
 * x86-vs-AArch64 fault only real hardware shows; emulators don't model it. */
alignas(16) u8 __nx_exception_stack[0x8000];
u64 __nx_exception_stack_size = sizeof(__nx_exception_stack);

/* Readable memory at p (8 bytes), for walking a stack that may be broken. */
static int crash_readable(uintptr_t p)
{
    MemoryInfo mi;
    u32 pi;
    if (!p || (p & 7) || R_FAILED(svcQueryMemory(&mi, &pi, p)))
        return 0;
    return (mi.perm & Perm_R) && p + 16 <= mi.addr + mi.size;
}

void __libnx_exception_handler(ThreadExceptionDump *ctx)
{
    /* __start__ is an absolute 0 in switch.ld, not the load address: every
     * "elf +" offset came out as the raw pc. The code mapping that holds
     * this function starts at the NRO's load address. */
    uintptr_t base = (uintptr_t)__start__, end = 0, fp;
    MemoryInfo mi;
    u32 pi;
    int i;

    if (R_SUCCEEDED(svcQueryMemory(&mi, &pi, (u64)(uintptr_t)&__libnx_exception_handler))) {
        base = (uintptr_t)mi.addr;
        end = (uintptr_t)(mi.addr + mi.size);
    }
    fprintf(stderr, "[CRASH] exception 0x%X at pc=0x%llX (elf +0x%llX), "
                    "far=0x%llX, lr elf +0x%llX\n",
            ctx->error_desc,
            (unsigned long long)ctx->pc.x,
            (unsigned long long)(ctx->pc.x - base),
            (unsigned long long)ctx->far.x,
            (unsigned long long)(ctx->lr.x - base));
    fprintf(stderr, "  aarch64-none-elf-addr2line -f -e work/elf/mcdub3-<build>.elf 0x%llX\n",
            (unsigned long long)(ctx->pc.x - base));
    for (i = 0; i < 29; i += 4)
        fprintf(stderr, "  x%-2d %016llX %016llX %016llX %016llX\n", i,
                (unsigned long long)ctx->cpu_gprs[i].x,
                (unsigned long long)(i + 1 < 29 ? ctx->cpu_gprs[i + 1].x : ctx->fp.x),
                (unsigned long long)(i + 2 < 29 ? ctx->cpu_gprs[i + 2].x : ctx->lr.x),
                (unsigned long long)(i + 3 < 29 ? ctx->cpu_gprs[i + 3].x : ctx->sp.x));
    /* The frame-pointer chain: return addresses in the NRO, as elf offsets. */
    fprintf(stderr, "  host stack (elf offsets, innermost first):");
    for (fp = (uintptr_t)ctx->fp.x, i = 0; i < 24 && crash_readable(fp); i++) {
        uintptr_t next = ((uintptr_t *)fp)[0], ret = ((uintptr_t *)fp)[1];
        if (ret >= base && ret < end)
            fprintf(stderr, " %llX", (unsigned long long)(ret - base));
        if (next <= fp)
            break;
        fp = next;
    }
    fprintf(stderr, "\n");
    print_guest_state();
    log_flush_crash();
    svcExitProcess();
}

/* ------------------------------------------------------------------ */
/* Entry points used by main.c                                         */
/* ------------------------------------------------------------------ */

void switch_error_dialog(const char *msg)
{
    ErrorApplicationConfig c;

    if (R_SUCCEEDED(errorApplicationCreate(&c, msg, NULL)))
        errorApplicationShow(&c);
}

/* abort() -- a library giving up (deko3d on a GPU error, an assert) -- ended
 * the process with the last seconds of the log still in the ring
 * (2026-12-10, a race load under deko3d). Say so, with the host stack,
 * and write the ring out first. */
static void on_abort(int sig)
{
    uintptr_t base = 0, end = 0, fp = (uintptr_t)__builtin_frame_address(0);
    MemoryInfo mi;
    u32 pi;
    int i;
    (void)sig;
    if (R_SUCCEEDED(svcQueryMemory(&mi, &pi, (u64)(uintptr_t)&on_abort))) {
        base = (uintptr_t)mi.addr;
        end = (uintptr_t)(mi.addr + mi.size);
    }
    fprintf(stderr, "[CRASH] abort(); host stack (elf offsets, innermost first):");
    for (i = 0; i < 24 && crash_readable(fp); i++) {
        uintptr_t next = ((uintptr_t *)fp)[0], ret = ((uintptr_t *)fp)[1];
        if (ret >= base && ret < end)
            fprintf(stderr, " %llX", (unsigned long long)(ret - base));
        if (next <= fp)
            break;
        fp = next;
    }
    fprintf(stderr, "\n");
    print_guest_state();
    log_flush_crash();
    svcExitProcess();
}

/* For a renderer about to give up: the log onto the card now. */
void switch_log_flush_now(void)
{
    log_flush_crash();
}

void switch_boot(void)
{
    log_open();
    signal(SIGABRT, on_abort);
    printf("[switch] " MC3_APP " starting (%s)\n",
           appletGetAppletType() == AppletType_Application
               ? "title takeover" : "applet mode: expect too little memory");
    env_file_apply();
    nx_menu_boot();                      /* the public build: its fixed options */
    /* Keep the console awake through long loads and movies. */
    appletSetMediaPlaybackState(true);
    /* Video capture (the Capture button's 30 s clips): with VideoCapture
     * "Enabled" in the host's NACP (our forwarders', switch/nsp.sh) the
     * application must hand the system its recording buffer, 96 MB, or a
     * clip comes out a second long (2026-10-27). Title takeover only;
     * MC3_RECORDING=0 keeps the memory. */
    {
        const char *e = getenv("MC3_RECORDING");
        bool ok = false;
        Result rc;
        if (appletGetAppletType() != AppletType_Application || (e && e[0] == '0')) {
            printf("[switch] video capture: not set up (%s)\n",
                   e && e[0] == '0' ? "MC3_RECORDING=0" : "applet mode");
        } else if (R_FAILED(rc = appletIsGamePlayRecordingSupported(&ok)) || !ok) {
            printf("[switch] video capture: not supported by the host title (0x%X)\n", rc);
        } else if (R_FAILED(rc = appletInitializeGamePlayRecording())
                   || R_FAILED(rc = appletSetGamePlayRecordingState(true))) {
            printf("[switch] video capture: setup failed (0x%X)\n", rc);
        } else {
            printf("[switch] video capture: on (30 s clips; MC3_RECORDING=0 off)\n");
        }
    }
}

/* ── Back to the launcher (+ and R held a second, in game) ─────────────
 *
 * hbloader starts a next NRO when this one returns (envSetNextLoad), as the
 * launcher starts the game. The game's threads never end on their own, so
 * the main thread: asks the renderer to let go of the screen (it does at its
 * next flip and parks: switch_launcher_parked), stops the sound, pauses every
 * other thread, writes the log out without locks (a paused thread may hold
 * one) and leaves through __libnx_exit, past stdio's flush for the same
 * reason. Settings are the launcher's; nothing of the game's is saved here. */
static volatile int s_to_launcher, s_renderer_parked;

void switch_request_launcher(void)
{
    if (!s_to_launcher) {
        s_to_launcher = 1;
        fprintf(stderr, "[switch] + and R held: back to the launcher\n");
    }
}

int switch_launcher_wanted(void)
{
    return s_to_launcher;
}

void switch_launcher_parked(void)
{
    s_renderer_parked = 1;
}

extern void xa2_shutdown(void) __attribute__((weak));
extern void __libnx_exit(int rc) __attribute__((noreturn));

/* ── A sampling profiler of the host code (RECOMP_HOSTPROF=1) ─────────
 *
 * No perf on the console: a thread pauses every other thread 250 times a
 * second, reads its pc (svcGetThreadContext3) and counts it in 32-byte
 * buckets of the NRO, as elf offsets for addr2line. MC3_PERF's report prints
 * each thread's hottest buckets every 30 s (switch_hostprof_report). The
 * sampler starts at the first report, when the game's threads exist. */
#define HP_THREADS 40
#define HP_SLOTS   4096
typedef struct {
    Thread  *t;
    uint32_t total;
    uint32_t key[HP_SLOTS];             /* elf offset >> 5, plus 1; 0 empty */
    uint32_t cnt[HP_SLOTS];
} HpThread;
static HpThread     *s_hp;
static int           s_hp_n;
static volatile int  s_hp_on, s_hp_stop;
static Thread        s_hp_thread;
static Mutex         s_hp_lock;
static uintptr_t     s_hp_base, s_hp_end;
static int           s_hp_reports;

static void hp_count(HpThread *h, uintptr_t pc)
{
    uint32_t k, i;
    if (pc < s_hp_base || pc >= s_hp_end)
        k = 1;                          /* outside the NRO: the kernel, a svc */
    else
        k = (uint32_t)((pc - s_hp_base) >> 5) + 2;
    h->total++;
    for (i = (k * 2654435761u) & (HP_SLOTS - 1);; i = (i + 1) & (HP_SLOTS - 1))
        if (h->key[i] == k || !h->key[i]) {
            h->key[i] = k;
            h->cnt[i]++;
            return;
        }
}

static void hp_main(void *arg)
{
    (void)arg;
    while (!s_hp_stop) {
        int i;
        Thread *t;
        mutexLock(&s_hp_lock);
        /* the threads after this one in libnx's list: all that ran before */
        for (t = threadGetSelf()->next, i = 0; t && i < HP_THREADS; t = t->next, i++) {
            ThreadContext ctx;
            HpThread *h = &s_hp[i];
            if (h->t != t) {
                memset(h, 0, sizeof *h);
                h->t = t;
            }
            if (R_FAILED(svcSetThreadActivity(t->handle, ThreadActivity_Paused)))
                continue;
            if (R_SUCCEEDED(svcGetThreadContext3(&ctx, t->handle)))
                hp_count(h, (uintptr_t)ctx.pc.x);
            svcSetThreadActivity(t->handle, ThreadActivity_Runnable);
        }
        s_hp_n = i;
        mutexUnlock(&s_hp_lock);
        svcSleepThread(4000000ll);
    }
}

static void hp_stop(void)
{
    if (!s_hp_on)
        return;
    s_hp_stop = 1;
    threadWaitForExit(&s_hp_thread);
    threadClose(&s_hp_thread);
    s_hp_on = 0;
}

void switch_hostprof_report(void)
{
    static int checked, want;
    int i, j;
    if (!checked) {
        const char *e = getenv("RECOMP_HOSTPROF");
        checked = 1;
        want = e && *e == '1';
    }
    if (!want)
        return;
    if (!s_hp_on) {
        MemoryInfo mi;
        u32 pi;
        if (R_FAILED(svcQueryMemory(&mi, &pi, (u64)(uintptr_t)&hp_main)))
            return;
        s_hp_base = (uintptr_t)mi.addr;
        s_hp_end = (uintptr_t)(mi.addr + mi.size);
        s_hp = calloc(HP_THREADS, sizeof *s_hp);
        if (!s_hp)
            return;
        mutexInit(&s_hp_lock);
        if (R_FAILED(threadCreate(&s_hp_thread, hp_main, NULL, NULL, 0x4000, 0x24, 3))
            && R_FAILED(threadCreate(&s_hp_thread, hp_main, NULL, NULL, 0x4000, 0x24, -2)))
            return;
        threadStart(&s_hp_thread);
        s_hp_on = 1;
        fprintf(stderr, "[hostprof] sampling every 4 ms; code at %llX..%llX\n",
                (unsigned long long)s_hp_base, (unsigned long long)s_hp_end);
        return;
    }
    if (++s_hp_reports % 3)
        return;                         /* every third report: 30 s of samples */
    mutexLock(&s_hp_lock);
    /* every bucket, for summing by function off the console (hostprof.txt) */
    FILE *hf = fopen(APP_DIR "/hostprof.txt", "a");
    if (hf)
        fprintf(hf, "report %d\n", s_hp_reports);
    for (i = 0; i < s_hp_n; i++) {
        HpThread *h = &s_hp[i];
        uint32_t top_k[16] = {0}, top_c[16] = {0}, kern = 0;
        char line[700];
        size_t q;
        if (h->total < 200)
            continue;
        for (j = 0; j < HP_SLOTS; j++) {
            int s;
            if (!h->key[j])
                continue;
            if (h->key[j] == 1) {
                kern = h->cnt[j];
                continue;
            }
            for (s = 0; s < 16 && top_c[s] >= h->cnt[j]; s++)
                ;
            if (s < 16) {
                memmove(&top_k[s + 1], &top_k[s], (15 - s) * sizeof top_k[0]);
                memmove(&top_c[s + 1], &top_c[s], (15 - s) * sizeof top_c[0]);
                top_k[s] = h->key[j];
                top_c[s] = h->cnt[j];
            }
        }
        q = (size_t)snprintf(line, sizeof line, "[hostprof] thread %p: %u samples, %u%% outside the NRO;",
                             (void *)h->t, h->total, kern * 100 / h->total);
        for (j = 0; j < 16 && top_c[j]; j++)
            q += (size_t)snprintf(line + q, sizeof line - q, " %X:%u",
                                  (top_k[j] - 2) << 5, top_c[j] * 1000 / h->total);
        fprintf(stderr, "%s\n", line);
        if (hf) {
            fprintf(hf, "thread %p %u\n", (void *)h->t, h->total);
            for (j = 0; j < HP_SLOTS; j++)
                if (h->key[j] > 1 && h->cnt[j] >= 2)
                    fprintf(hf, "%X %u\n", (h->key[j] - 2) << 5, h->cnt[j]);
        }
        memset(h->key, 0, sizeof h->key);
        memset(h->cnt, 0, sizeof h->cnt);
        h->total = 0;
    }
    if (hf)
        fclose(hf);
    mutexUnlock(&s_hp_lock);
}

static Handle s_pause_keep;
static int     s_paused;
static Thread *s_paused_t[64];

extern int nx_release_all(void) __attribute__((weak));

static void pause_probe(void *arg)
{
    /* libnx links a thread into its list when it starts running (_EntryWrap),
     * at the head: from this one, every other thread follows. */
    Thread *t;
    (void)arg;
    for (t = threadGetSelf()->next; t; t = t->next)
        if (t->handle != s_pause_keep
            && R_SUCCEEDED(svcSetThreadActivity(t->handle, ThreadActivity_Paused))
            && s_paused < (int)(sizeof s_paused_t / sizeof s_paused_t[0]))
            s_paused_t[s_paused++] = t;
}

/* The paused threads' stacks unmapped: libnx mirrors each stack from the
 * heap (svcMapMemory), and the loader cannot take back a heap with aliases
 * in it. The threads never run again. */
extern char __tls_start[], __tls_end[];

static void unmap_paused_stacks(void)
{
    /* libnx maps the stack, the TLS image and its thread record as one
     * block: threadClose's size, page rounded. */
    size_t extra = (((size_t)(__tls_end - __tls_start) + 0xF) & ~(size_t)0xF) + 0x270;
    int i, n = 0, bad = 0;
    for (i = 0; i < s_paused; i++) {
        Thread *t = s_paused_t[i];
        size_t sz = (t->stack_sz + extra + 0xFFF) & ~(size_t)0xFFF;
        Result rc;
        if (!t->stack_mem || !t->stack_mirror || t->stack_mirror == t->stack_mem)
            continue;
        rc = svcUnmapMemory(t->stack_mirror, t->stack_mem, sz);
        if (R_SUCCEEDED(rc))
            n++;
        else if (bad++ < 3)
            fprintf(stderr, "[switch] stack %p from %p (+%zX) not unmapped: 0x%X\n",
                    t->stack_mirror, t->stack_mem, sz, rc);
    }
    fprintf(stderr, "[switch] %d thread stacks unmapped, %d failed\n", n, bad);
}

/* Stacks no Thread names any more (threads that ended and were never
 * joined): each mirror region is matched by trying the heap's locked pages
 * as its source -- the kernel undoes only the true pair. */
static void unmap_stray_stacks(void)
{
    enum { MAXR = 64 };
    u64 mir_a[MAXR], mir_s[MAXR], lk_a[MAXR], lk_s[MAXR];
    int nm = 0, nl = 0, i, j, freed = 0;
    MemoryInfo mi;
    u32 pi;
    u64 a = 0;
    while (R_SUCCEEDED(svcQueryMemory(&mi, &pi, a))) {
        u32 type = mi.type & 0xFF;
        if (type == MemType_MappedMemory && nm < MAXR) {
            mir_a[nm] = mi.addr; mir_s[nm++] = mi.size;
        } else if ((type == MemType_Heap || type == MemType_CodeMutable)
                   && (mi.attr & MemAttr_IsBorrowed) && mi.size <= (16u << 20) && nl < MAXR) {
            lk_a[nl] = mi.addr; lk_s[nl++] = mi.size;
        }
        if (mi.addr + mi.size <= a)
            break;
        a = mi.addr + mi.size;
        if (!a)
            break;
    }
    for (i = 0; i < nm; i++) {
        int done = 0;
        for (j = 0; j < nl && !done; j++) {
            u64 o;
            if (lk_s[j] < mir_s[i])
                continue;
            for (o = 0; o + mir_s[i] <= lk_s[j] && !done; o += 0x1000)
                if (R_SUCCEEDED(svcUnmapMemory((void *)mir_a[i], (void *)(lk_a[j] + o), mir_s[i])))
                    done = 1;
        }
        freed += done;
    }
    fprintf(stderr, "[switch] %d of %d leftover stack mirrors unmapped\n", freed, nm);
}

/* deko3d's CPU-uncached memory blocks (never destroyed: the device went
 * first) leave the heap marked uncached, and the loader cannot take a heap
 * back with attributes on it. */
static void heap_attrs_reset(void)
{
    MemoryInfo mi;
    u32 pi;
    u64 a = 0;
    int n = 0, bad = 0;
    while (R_SUCCEEDED(svcQueryMemory(&mi, &pi, a))) {
        if ((mi.type & 0xFF) == MemType_Heap && (mi.attr & MemAttr_IsUncached)) {
            if (R_SUCCEEDED(svcSetMemoryAttribute((void *)mi.addr, mi.size, MemAttr_IsUncached, 0)))
                n++;
            else
                bad++;
        }
        if (mi.addr + mi.size <= a)
            break;
        a = mi.addr + mi.size;
        if (!a)
            break;
    }
    fprintf(stderr, "[switch] %d uncached heap ranges reset, %d failed\n", n, bad);
}

/* What is still mapped other than plain heap, code and free space: what the
 * loader may trip on, if it still fails. */
static void log_memory_map(void)
{
    MemoryInfo mi;
    u32 pi;
    u64 a = 0;
    int lines = 0;
    while (lines < 80 && R_SUCCEEDED(svcQueryMemory(&mi, &pi, a))) {
        u32 type = mi.type & 0xFF;
        if (mi.attr || (type != MemType_Unmapped && type != MemType_Heap
                        && type != MemType_CodeStatic && type != MemType_ModuleCodeStatic
                        && type != MemType_ModuleCodeMutable && type != MemType_CodeMutable
                        && type != MemType_Reserved)) {
            fprintf(stderr, "[switch] map %010llX +%8llX KB  type %02X attr %X perm %X\n",
                    (unsigned long long)mi.addr, (unsigned long long)(mi.size >> 10),
                    type, mi.attr, mi.perm);
            lines++;
        }
        if (mi.addr + mi.size <= a)
            break;
        a = mi.addr + mi.size;
        if (!a)
            break;
    }
}

static void pause_other_threads(void)
{
    Thread probe;
    s_pause_keep = threadGetCurHandle();
    s_paused = 0;
    if (R_FAILED(threadCreate(&probe, pause_probe, NULL, NULL, 0x4000, 0x2C, -2)))
        return;
    if (R_SUCCEEDED(threadStart(&probe)))
        threadWaitForExit(&probe);
    threadClose(&probe);
    fprintf(stderr, "[switch] %d threads paused\n", s_paused);
}

static void to_launcher(void)
{
    static char path[256], args[300];
    int i;
    snprintf(path, sizeof path, APP_DIR "/" MC3_SD_DIR ".nro");
    snprintf(args, sizeof args, "\"%s\"", path);
    for (i = 0; i < 40 && !s_renderer_parked; i++)       /* up to 2 s */
        svcSleepThread(50000000ll);
    if (!s_renderer_parked)
        fprintf(stderr, "[switch] the renderer did not let go of the screen in 2 s\n");
    hp_stop();
    if (xa2_shutdown)
        xa2_shutdown();
    pause_other_threads();
    unmap_paused_stacks();
    unmap_stray_stacks();
    heap_attrs_reset();
    if (nx_release_all)
        nx_release_all();
    log_memory_map();
    if (!envHasNextLoad() || R_FAILED(envSetNextLoad(path, args)))
        fprintf(stderr, "[switch] the loader cannot start %s: exiting\n", path);
    fprintf(stderr, "[switch] next: %s\n", path);
    appletSetMediaPlaybackState(false);
    log_flush_crash();
    if (s_log_fd >= 0)
        close(s_log_fd);
    if (s_sockets)
        socketExit();
    __libnx_exit(0);
}

/* The main thread, while the game runs on its own thread. */
void switch_wait_game(pthread_t th, volatile int *done)
{
    while (!*done) {
        if (s_to_launcher)
            to_launcher();
        svcSleepThread(50000000ll);
    }
    pthread_join(th, NULL);
}

void switch_shutdown(void)
{
    appletSetMediaPlaybackState(false);
    if (s_writer_on) {
        s_writer_on = 0;
        condvarWakeAll(&s_ring_cv);
        threadWaitForExit(&s_writer);
        threadClose(&s_writer);
    }
    log_flush();
    if (s_log_fd >= 0)
        close(s_log_fd);
    if (s_sockets)
        socketExit();
}
