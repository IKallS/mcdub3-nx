/* nx_menu.c -- the in-game menu (Switch, deko3d builds).
 *
 * + and R together open it over the game (xboxrecomp/src/input/xinput_nx.c
 * asks, nv2a_dk.c's flip shows it and holds the frame, so the game waits).
 * Settings change at once, the render scale as the menu closes, and are
 * written to the settings file (<app>_env.txt) for the launcher and the
 * next start. "Sair do jogo" ends the process the way the kernel cleans up
 * after it (svcExitProcess), as gow-collection-nx's menu does: leaving with
 * the game's threads and the GPU still running is what crashed the return
 * to the launcher.
 *
 * Text is drawn with FreeType from the system's shared font, as the
 * launcher (switch/launcher/source/main.c) draws it.
 */
#include <switch.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef MC3_SD_DIR
#define MC3_SD_DIR "mcdub3-nx"
#endif
#ifndef MC3_APP
#define MC3_APP "mcdub3"
#endif
#define ENV_PATH "sdmc:/switch/" MC3_SD_DIR "/" MC3_APP "_env.txt"

/* What the renderer and the runtime offer (absent in an OpenGL build). */
extern void nv2a_dk_set_scale(double k) __attribute__((weak));
extern void nv2a_dk_set_blur(int level) __attribute__((weak));
extern void nv2a_dk_set_osd(int on) __attribute__((weak));
extern void nv2a_dk_set_upscale(int fsr) __attribute__((weak));
extern void nv2a_dk_set_fxaa(int on) __attribute__((weak));
extern void nv2a_dk_set_sharpen(float k) __attribute__((weak));
extern void nv2a_dk_set_aniso(int a) __attribute__((weak));
extern void nv2a_dk_set_ui_scale(int k) __attribute__((weak));
extern void nv2a_dk_set_drs(double lowest) __attribute__((weak));
extern void nv2a_pb_set_cull(int on) __attribute__((weak));
extern void xa2_set_master_volume(float v) __attribute__((weak));
extern void xbox_vblank_set_hz(int hz) __attribute__((weak));
extern void nv2a_dk_set_clocks(int on) __attribute__((weak));
extern void nv2a_dk_set_texcheck(int fast) __attribute__((weak));
extern void nv2a_pb_set_bulk(int on) __attribute__((weak));
extern void nv2a_dk_capture(uint32_t delay) __attribute__((weak));
extern void switch_log_flush_now(void) __attribute__((weak));

#define W 720
#ifdef MC3_PUBLIC
#define H 420                    /* six rows and "leave" */
#else
#define H 700
#endif

/* ── Options ───────────────────────────────────────────────────────── */
typedef struct { const char *val, *label; } Choice;
typedef struct {
    const char *key, *label, *hint;
    const Choice *ch;
    int n, def, cur, numeric;
} Option;

static const Choice ch_scale[] = {
    { "1", "1x (720x480)" }, { "1.25", "1.25x (900x600)" },
    { "1.5", "1.5x (1080x720)" }, { "2", "2x (1440x960)" } };
static const Choice ch_blur[] = {
    { "0", "Nenhum" }, { "1", "Baixo" }, { "2", "Médio" }, { "3", "Alto" }, { "4", "Original" } };
static const Choice ch_fps[] = { { "60", "30 (original)" }, { "120", "60" } };
static const Choice ch_texcheck[] = { { "0", "Completa" }, { "1", "Rápida" } };
static const Choice ch_clocks[] = { { "0", "Sistema" }, { "1", "Máximo" } };
static const Choice ch_capture[] = { { "0", "Não" }, { "1", "Ao fechar o menu" } };
static const Choice ch_onoff[] = { { "0", "Desligado" }, { "1", "Ligado" } };
static const Choice ch_upscale[] = { { "bilinear", "Bilinear" }, { "fsr", "FSR 1.0" } };
static const Choice ch_sharp[] = {
    { "0", "Desligada" }, { "0.1", "1" }, { "0.2", "2" }, { "0.3", "3" }, { "0.4", "4" },
    { "0.5", "5" }, { "0.6", "6" }, { "0.7", "7" }, { "0.8", "8" }, { "0.9", "9" }, { "1", "10" } };
static const Choice ch_aniso[] = {
    { "1", "Desligado" }, { "2", "2x" }, { "4", "4x" }, { "8", "8x" }, { "16", "16x" } };
static const Choice ch_ui[] = { { "1", "1x" }, { "2", "2x" }, { "3", "3x" } };
static const Choice ch_drs[] = {
    { "0", "Desligada" }, { "0.75", "Até 75%" }, { "0.6", "Até 60%" }, { "0.5", "Até 50%" } };
static const Choice ch_volume[] = {
    { "0", "0%" }, { "10", "10%" }, { "20", "20%" }, { "30", "30%" }, { "40", "40%" },
    { "50", "50%" }, { "60", "60%" }, { "70", "70%" }, { "80", "80%" }, { "90", "90%" },
    { "100", "100%" } };
#define N(a) ((int)(sizeof(a) / sizeof((a)[0])))

enum { O_SCALE, O_DRS, O_FPS, O_CLOCKS, O_UPSCALE, O_SHARP, O_FXAA, O_ANISO, O_UI, O_BLUR,
       O_OSD, O_CULL, O_TEXCHECK, O_BULK, O_CAPTURE, O_VOLUME, O_N };
static Option s_opt[O_N] = {
    { "RECOMP_GL_SCALE", "Resolução",
      "Vale assim que o menu fecha. Mais alta: mais nítida e mais pesada.",
      ch_scale, N(ch_scale), 0, 0, 1 },
    { "RECOMP_DK_DRS", "Resolução dinâmica",
      "Baixa a resolução só quando a GPU não dá conta do FPS. Melhor com FSR.",
      ch_drs, N(ch_drs), 0, 0, 1 },
    { "RECOMP_VBLANK_HZ", "Limite de FPS",
      "60: passa do limite de 30 do Xbox, até onde o Switch aguentar.",
      ch_fps, N(ch_fps), 0, 0, 1 },
    { "RECOMP_CLOCKS", "Clocks do console",
      "Máximo: CPU 1785, GPU 768 (921 na base), RAM 1600 MHz. Gasta mais bateria.",
      ch_clocks, N(ch_clocks), 0, 0, 1 },
    { "RECOMP_GL_UPSCALE", "Ampliação para a tela",
      "FSR 1.0: mais nítido ao ampliar uma resolução baixa. Um pouco mais pesado.",
      ch_upscale, N(ch_upscale), 0, 0, 0 },
    { "RECOMP_GL_SHARPEN", "Nitidez",
      "Realce de contornos na imagem final.",
      ch_sharp, N(ch_sharp), 5, 5, 1 },
    { "RECOMP_GL_FXAA", "FXAA",
      "Suaviza serrilhados. Custa pouco.",
      ch_onoff, N(ch_onoff), 1, 1, 1 },
    { "RECOMP_GL_ANISO", "Filtro anisotrópico",
      "Texturas do chão mais nítidas de longe. Vale ao fechar o menu.",
      ch_aniso, N(ch_aniso), 2, 2, 1 },
    { "RECOMP_GL_UI_SCALE", "Menus e HUD",
      "Arte pequena (velocímetro, menus) ampliada. Vale ao fechar o menu.",
      ch_ui, N(ch_ui), 1, 1, 1 },
    { "RECOMP_DK_BLUR", "Desfoque de velocidade",
      "O borrão ao correr. Original: como o jogo desenha.",
      ch_blur, N(ch_blur), 2, 2, 1 },
    { "RECOMP_OSD", "FPS e temperatura na tela",
      "FPS, temperatura e uso de CPU e GPU no canto.",
      ch_onoff, N(ch_onoff), 0, 0, 1 },
    { "RECOMP_CULL", "Descartar fora da tela",
      "O processador testa cada objeto antes de desenhar.",
      ch_onoff, N(ch_onoff), 1, 1, 1 },
    { "RECOMP_DK_TEXFAST", "Checagem de texturas",
      "Teste: Completa confere cada textura inteira (bem mais lenta).",
      ch_texcheck, N(ch_texcheck), 1, 1, 1 },
    { "RECOMP_PB_BULK", "Comandos em bloco",
      "Teste: Desligado manda cada comando da GPU um por um (mais lento).",
      ch_onoff, N(ch_onoff), 1, 1, 1 },
    { "RECOMP_DK_CAPTURE", "Capturar frame",
      "Teste: grava uma imagem e os detalhes do jogo 2 s depois de fechar o menu.",
      ch_capture, N(ch_capture), 0, 0, 1 },
    { "RECOMP_AUDIO_VOLUME", "Volume",
      "Acima de 50% a música do jogo pode saturar.",
      ch_volume, N(ch_volume), 5, 5, 1 },
};
/* The rows shown. The public build (MC3_PUBLIC, the release) shows six and
 * holds every other option at its default, nv2a_menu_boot; the test build
 * shows them all. */
#ifdef MC3_PUBLIC
static const int s_rows[] = { O_SCALE, O_CLOCKS, O_FXAA, O_ANISO, O_BLUR, O_OSD };
#else
static const int s_rows[] = { O_SCALE, O_DRS, O_FPS, O_CLOCKS, O_UPSCALE, O_SHARP, O_FXAA,
                              O_ANISO, O_UI, O_BLUR, O_OSD, O_CULL, O_TEXCHECK, O_BULK,
                              O_CAPTURE, O_VOLUME };
#endif
#define NROWS N(s_rows)
#define ROW_EXIT NROWS           /* the last row: leave the game */
#define ROWS (NROWS + 1)

static int choice_of(const Option *o, const char *v)
{
    int i, best = -1;
    double d = 1e9, x = atof(v);
    for (i = 0; i < o->n; i++) {
        if (!strcmp(o->ch[i].val, v))
            return i;
        if (o->numeric) {
            double e = atof(o->ch[i].val) - x;
            if (e < 0) e = -e;
            if (e < d) { d = e; best = i; }
        }
    }
    return best;
}

static void options_load(void)
{
    int i;
    for (i = 0; i < O_N; i++) {
        const char *v = getenv(s_opt[i].key);
        int k = v && *v ? choice_of(&s_opt[i], v) : -1;
        s_opt[i].cur = k >= 0 ? k : s_opt[i].def;
    }
}

/* Before the game starts (src/switch_nx.c, after the settings file): in the
 * public build every option it does not show is held at its default (60 fps,
 * sharpening 5, ...), whatever an older settings file says, the volume
 * excepted; the shown ones take their default when the file has none. */
void nx_menu_boot(void)
{
#ifdef MC3_PUBLIC
    int i, k;
    s_opt[O_FPS].def = 1;                /* 60 fps */
    s_opt[O_FXAA].def = 0;               /* off */
    s_opt[O_BLUR].def = 1;               /* low */
    s_opt[O_SCALE].def = 2;              /* 1.5x (1080x720) */
    s_opt[O_CLOCKS].def = 1;             /* the highest */
    s_opt[O_SHARP].def = 5;
    for (i = 0; i < O_N; i++) {
        const char *v = getenv(s_opt[i].key);
        int shown = 0;
        for (k = 0; k < (int)NROWS; k++)
            shown |= s_rows[k] == i;
        if ((!shown && i != O_VOLUME) || !v || !*v)
            setenv(s_opt[i].key, s_opt[i].ch[s_opt[i].def].val, 1);
    }
#endif
}

/* One option changed: into the environment, and into the game now. */
static void option_apply(int i)
{
    const Option *o = &s_opt[i];
    const char *v = o->ch[o->cur].val;
    setenv(o->key, v, 1);
    printf("[menu] %s=%s (%s)\n", o->key, v, o->ch[o->cur].label);
    switch (i) {
    case O_SCALE:  if (nv2a_dk_set_scale) nv2a_dk_set_scale(atof(v)); break;
    case O_BLUR:   if (nv2a_dk_set_blur) nv2a_dk_set_blur(atoi(v)); break;
    case O_OSD:    if (nv2a_dk_set_osd) nv2a_dk_set_osd(atoi(v)); break;
    case O_UPSCALE: if (nv2a_dk_set_upscale) nv2a_dk_set_upscale(!strcmp(v, "fsr")); break;
    case O_SHARP:  if (nv2a_dk_set_sharpen) nv2a_dk_set_sharpen((float)atof(v)); break;
    case O_FXAA:   if (nv2a_dk_set_fxaa) nv2a_dk_set_fxaa(atoi(v)); break;
    case O_ANISO:  if (nv2a_dk_set_aniso) nv2a_dk_set_aniso(atoi(v)); break;
    case O_UI:     if (nv2a_dk_set_ui_scale) nv2a_dk_set_ui_scale(atoi(v)); break;
    case O_DRS:    if (nv2a_dk_set_drs) nv2a_dk_set_drs(atof(v)); break;
    case O_CULL:   if (nv2a_pb_set_cull) nv2a_pb_set_cull(atoi(v)); break;
    case O_FPS:    if (xbox_vblank_set_hz) xbox_vblank_set_hz(atoi(v)); break;
    case O_CLOCKS: if (nv2a_dk_set_clocks) nv2a_dk_set_clocks(atoi(v)); break;
    case O_TEXCHECK: if (nv2a_dk_set_texcheck) nv2a_dk_set_texcheck(atoi(v)); break;
    case O_BULK:   if (nv2a_pb_set_bulk) nv2a_pb_set_bulk(atoi(v)); break;
    case O_CAPTURE: if (nv2a_dk_capture && atoi(v)) nv2a_dk_capture(120); break;
    default: break;                          /* the volume: as the menu closes */
    }
}

/* The settings file with these keys set; every other line kept. */
static void env_save(void)
{
    char *line[512], buf[1024];
    int n = 0, i, j, done[O_N] = { 0 };
    FILE *f = fopen(ENV_PATH, "r");
    if (f) {
        while (n < (int)(sizeof line / sizeof line[0]) && fgets(buf, sizeof buf, f)) {
            buf[strcspn(buf, "\r\n")] = 0;
            line[n++] = strdup(buf);
        }
        fclose(f);
    }
    f = fopen(ENV_PATH ".new", "w");
    if (!f)
        goto out;
    for (j = 0; j < n; j++) {
        int hit = -1;
        if (!line[j])
            continue;
        for (i = 0; i < O_N && hit < 0; i++) {
            size_t k = strlen(s_opt[i].key);
            const char *l = line[j][0] == '#' ? line[j] + 1 : line[j];
            if (!strncmp(l, s_opt[i].key, k) && l[k] == '=' && (line[j][0] != '#' || !done[i]))
                hit = i;
        }
        if (hit >= 0 && line[j][0] == '#') {
            /* the template's commented line: ours goes there unless set elsewhere */
            int set = 0, k;
            size_t kl = strlen(s_opt[hit].key);
            for (k = 0; k < n; k++)
                if (line[k] && !strncmp(line[k], s_opt[hit].key, kl) && line[k][kl] == '=')
                    set = 1;
            if (set)
                hit = -1;
        }
        if (hit >= 0) {
            if (!done[hit])
                fprintf(f, "%s=%s\n", s_opt[hit].key, s_opt[hit].ch[s_opt[hit].cur].val);
            done[hit] = 1;
        } else {
            fprintf(f, "%s\n", line[j]);
        }
    }
    for (i = 0; i < O_N; i++)
        if (!done[i])
            fprintf(f, "%s=%s\n", s_opt[i].key, s_opt[i].ch[s_opt[i].cur].val);
    if (fclose(f) == 0) {
        remove(ENV_PATH);
        rename(ENV_PATH ".new", ENV_PATH);
    }
out:
    for (j = 0; j < n; j++)
        free(line[j]);
}

/* ── Drawing (as the launcher) ─────────────────────────────────────── */
static uint32_t   s_px[W * H];          /* RGBA8888 little-endian: 0xAABBGGRR */
static FT_Library s_ft;
static FT_Face    s_font, s_font_ext;

static inline uint32_t rgb(int r, int g, int b) { return 0xFF000000u | (uint32_t)b << 16 | (uint32_t)g << 8 | (uint32_t)r; }

static inline void blend(uint32_t *d, uint32_t c, int a)
{
    uint32_t s = *d;
    int r = (int)(s & 0xFF), g = (int)(s >> 8 & 0xFF), b = (int)(s >> 16 & 0xFF);
    int cr = (int)(c & 0xFF), cg = (int)(c >> 8 & 0xFF), cb = (int)(c >> 16 & 0xFF);
    r += (cr - r) * a / 255;
    g += (cg - g) * a / 255;
    b += (cb - b) * a / 255;
    *d = 0xFF000000u | (uint32_t)b << 16 | (uint32_t)g << 8 | (uint32_t)r;
}

static void rect(int x, int y, int w, int h, uint32_t c, int a)
{
    int i, j;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > W) w = W - x;
    if (y + h > H) h = H - y;
    for (j = y; j < y + h; j++)
        for (i = x; i < x + w; i++)
            blend(&s_px[j * W + i], c, a);
}

static uint32_t utf8(const char **s)
{
    const unsigned char *p = (const unsigned char *)*s;
    uint32_t c = *p++;
    if (c >= 0xF0)      { c = (c & 7) << 18 | (p[0] & 63u) << 12 | (p[1] & 63u) << 6 | (p[2] & 63u); p += 3; }
    else if (c >= 0xE0) { c = (c & 15) << 12 | (p[0] & 63u) << 6 | (p[1] & 63u); p += 2; }
    else if (c >= 0xC0) { c = (c & 31) << 6 | (p[0] & 63u); p += 1; }
    *s = (const char *)p;
    return c;
}

static int text_run(int x, int y, int size, uint32_t col, const char *s, int draw)
{
    int pen = x;
    while (*s) {
        uint32_t cp = utf8(&s);
        FT_Face f = (cp >= 0xE000 && cp < 0xF900 && s_font_ext) ? s_font_ext : s_font;
        FT_GlyphSlot g;
        if (!f)
            break;
        FT_Set_Pixel_Sizes(f, 0, (FT_UInt)size);
        if (FT_Load_Char(f, cp, draw ? FT_LOAD_RENDER : FT_LOAD_DEFAULT))
            continue;
        g = f->glyph;
        if (draw) {
            int i, j;
            for (j = 0; j < (int)g->bitmap.rows; j++)
                for (i = 0; i < (int)g->bitmap.width; i++) {
                    int px = pen + g->bitmap_left + i, py = y - g->bitmap_top + j;
                    int a = g->bitmap.buffer[j * g->bitmap.pitch + i];
                    if (a && px >= 0 && px < W && py >= 0 && py < H)
                        blend(&s_px[py * W + px], col, a);
                }
        }
        pen += (int)(g->advance.x >> 6);
    }
    return pen - x;
}
#define text(x, y, sz, c, s) text_run((x), (y), (sz), (c), (s), 1)
static int text_w(int size, const char *s) { return text_run(0, 0, size, 0, s, 0); }

#define G_A    "\xee\x83\xa0"   /* U+E0E0, the Nintendo extension font */
#define G_B    "\xee\x83\xa1"
#define G_PLUS "\xee\x83\xaf"

/* ── State ─────────────────────────────────────────────────────────── */
static volatile int s_want, s_open, s_wait_release;
static int  s_ready, s_sel, s_confirm, s_dirty, s_vol_open;
static PadState s_pad;

static void draw(void)
{
    const uint32_t bg = rgb(16, 14, 28), accent = rgb(255, 40, 140), fg = rgb(230, 230, 236),
                   dim = rgb(150, 150, 165);
    int i, y = 102;
    for (i = 0; i < W * H; i++)
        s_px[i] = bg;
    rect(0, 0, W, 2, accent, 255);
    rect(0, H - 2, W, 2, accent, 255);
    rect(0, 0, 2, H, accent, 255);
    rect(W - 2, 0, 2, H, accent, 255);
    text(32, 52, 28, fg, "Midnight Club 3");
    text(32 + text_w(28, "Midnight Club 3 "), 52, 20, dim, "jogo pausado");
    rect(32, 66, W - 64, 1, dim, 120);
    for (i = 0; i < ROWS; i++, y += 34) {
        int sel = i == s_sel;
        if (sel)
            rect(20, y - 25, W - 40, 33, accent, 70);
        if (i < NROWS) {
            const Option *o = &s_opt[s_rows[i]];
            char v[64];
            snprintf(v, sizeof v, "<  %s  >", o->ch[o->cur].label);
            text(40, y, 20, sel ? fg : dim, o->label);
            text(W - 40 - text_w(20, v), y, 20, sel ? fg : dim, v);
        } else {
            text(40, y, 20, sel ? fg : dim, s_confirm ? "Aperte " G_A " de novo para sair do jogo" : "Sair do jogo");
        }
    }
    rect(32, H - 70, W - 64, 1, dim, 120);
    if (s_sel < NROWS)
        text(40, H - 44, 17, dim, s_opt[s_rows[s_sel]].hint);
    else
        text(40, H - 44, 17, dim, "Fecha o jogo. O que não foi salvo se perde.");
    {
        const char *keys = G_A " mudar    " G_B " / " G_PLUS " voltar ao jogo";
        text(W - 40 - text_w(17, keys), H - 16, 17, dim, keys);
    }
}

static void fonts_load(void)
{
    PlFontData std, ext;
    if (s_ready)
        return;
    s_ready = 1;
    plInitialize(PlServiceType_User);
    if (FT_Init_FreeType(&s_ft))
        return;
    if (R_SUCCEEDED(plGetSharedFontByType(&std, PlSharedFontType_Standard)))
        FT_New_Memory_Face(s_ft, std.address, std.size, 0, &s_font);
    if (R_SUCCEEDED(plGetSharedFontByType(&ext, PlSharedFontType_NintendoExt)))
        FT_New_Memory_Face(s_ft, ext.address, ext.size, 0, &s_font_ext);
    if (!s_font)
        fprintf(stderr, "[menu] no system font: the menu has no text\n");
}

static void leave_game(void)
{
    fprintf(stderr, "[menu] leaving the game\n");
    if (switch_log_flush_now)
        switch_log_flush_now();
    fsdevUnmountAll();
    svcExitProcess();
}

/* ── Called by the input (game thread) ─────────────────────────────── */
void nx_menu_request(void)
{
    if (!nv2a_dk_set_scale || s_open || s_wait_release)
        return;                          /* no deko3d renderer, or already */
    s_want = 1;
}

int nx_menu_input_blocked(u64 held)
{
    if (s_open || s_want)
        return 1;
    if (s_wait_release) {
        if (held)
            return 1;
        s_wait_release = 0;
    }
    return 0;
}

/* ── Called by the renderer's flip (executor thread) ───────────────── */
int nx_menu_wanted(void)
{
    return s_want;
}

/* One frame of the open menu: its picture, and 0 once it closes. */
int nx_menu_frame(const uint32_t **px, int *w, int *h, int *dirty)
{
    u64 down;
    *px = s_px;
    *w = W;
    *h = H;
    *dirty = 0;
    if (!s_open) {
        fonts_load();
        options_load();
        padInitializeDefault(&s_pad);
        padUpdate(&s_pad);               /* the + and R that opened it: not a press */
        s_sel = 0;
        s_confirm = 0;
        s_open = 1;
        s_want = 0;
        s_vol_open = s_opt[O_VOLUME].cur;
        if (xa2_set_master_volume)
            xa2_set_master_volume(0.0f);  /* quiet while paused */
        s_dirty = 1;
    }
    padUpdate(&s_pad);
    down = padGetButtonsDown(&s_pad);
    if (down & (HidNpadButton_B | HidNpadButton_Plus)) {
        int v = atoi(s_opt[O_VOLUME].ch[s_opt[O_VOLUME].cur].val);
        if (xa2_set_master_volume)
            xa2_set_master_volume((float)v / 100.0f);
        env_save();
        s_open = 0;
        s_wait_release = 1;
        return 0;
    }
    if (down & (HidNpadButton_AnyUp)) {
        s_sel = (s_sel + ROWS - 1) % ROWS;
        s_confirm = 0;
        s_dirty = 1;
    }
    if (down & (HidNpadButton_AnyDown)) {
        s_sel = (s_sel + 1) % ROWS;
        s_confirm = 0;
        s_dirty = 1;
    }
    if (s_sel < NROWS && (down & (HidNpadButton_AnyLeft | HidNpadButton_AnyRight | HidNpadButton_A))) {
        Option *o = &s_opt[s_rows[s_sel]];
        int step = (down & HidNpadButton_AnyLeft) ? -1 : 1;
        o->cur = (o->cur + step + o->n) % o->n;
        option_apply(s_rows[s_sel]);
        s_dirty = 1;
    }
    if (s_sel == ROW_EXIT && (down & HidNpadButton_A)) {
        if (s_confirm)
            leave_game();
        s_confirm = 1;
        s_dirty = 1;
    }
    if (s_dirty) {
        draw();
        s_dirty = 0;
        *dirty = 1;
    }
    return 1;
}
