/*
 * The Switch launcher: pick a preset (performance, balanced, quality) or set
 * the picture options one by one, then start the game.
 *
 * A homebrew NRO of its own, <MC3_SD_DIR>.nro beside the game's
 * <MC3_SD_DIR>-<edition>.nro files (sdmc:/switch/mcdub3remix-nx/). The
 * options are the game's own settings file, <MC3_APP>_env.txt in that folder
 * (KEY=VALUE, read once by the game at start, src/switch_nx.c): the launcher
 * rewrites only the keys it manages and keeps every other line. "Play" hands
 * the chosen edition's NRO to hbloader (envSetNextLoad), which starts it as
 * the launcher exits, so it keeps the full memory of title takeover.
 *
 * Drawn in software into a 1280x720 libnx framebuffer with the console's
 * own fonts (pl shared fonts through FreeType; the Nintendo extension font
 * has the button glyphs). Redrawn only when something changes. Idea and
 * layout after gow-collection-nx's launcher (MIT); written for this project.
 *
 * Buttons: up/down choose a row, left/right (or A on a row) change it,
 * L/R cycle the presets, ZL/ZR the tabs, Y the edition, A plays, X restores
 * the defaults, B or + saves and quits.
 */
#include <switch.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <dirent.h>
#include <time.h>
#include <math.h>

#ifndef LAUNCHER_TITLE
#define LAUNCHER_TITLE "Midnight Club 3"
#endif
#ifndef LAUNCHER_SUBTITLE
#define LAUNCHER_SUBTITLE "DUB Edition"
#endif
#ifndef LAUNCHER_APP
#define LAUNCHER_APP "mcdub3"
#endif
#ifndef LAUNCHER_DIR
#define LAUNCHER_DIR "mcdub3-nx"
#endif
#ifndef LAUNCHER_VERSION
#define LAUNCHER_VERSION "dev"
#endif

#define W 1280
#define H 720

/* ── Strings: Portuguese and English ─────────────────────────────────── */
static int s_lang;                             /* 0 pt, 1 en */
#define T(pt, en) (s_lang ? (en) : (pt))

/* ── Options ─────────────────────────────────────────────────────────── */
typedef struct {
    const char *val;                           /* NULL: the key commented out (unset) */
    const char *pt, *en;                       /* label */
} Choice;

typedef struct {
    int tab;
    const char *key;
    const char *pt, *en;                       /* row label */
    const char *hint_pt, *hint_en;
    const Choice *ch;
    int n, def, cur;
    int numeric;                               /* match values by number */
} Option;

#define C(v, p, e) { v, p, e }
static const Choice ch_scale[] = {
    C("1", "1x (720x480)", "1x (720x480)"), C("1.25", "1.25x (900x600)", "1.25x (900x600)"),
    C("1.5", "1.5x (1080x720)", "1.5x (1080x720)"), C("2", "2x (1440x960)", "2x (1440x960)") };
static const Choice ch_upscale[] = {
    C("bilinear", "Bilinear", "Bilinear"), C("fsr", "FSR 1.0", "FSR 1.0") };
static const Choice ch_sharp[] = {
    C("0", "Desligada", "Off"), C("0.1", "1", "1"), C("0.2", "2", "2"), C("0.3", "3", "3"),
    C("0.4", "4", "4"), C("0.5", "5", "5"), C("0.6", "6", "6"), C("0.7", "7", "7"),
    C("0.8", "8", "8"), C("0.9", "9", "9"), C("1", "10", "10") };
static const Choice ch_onoff[] = { C("0", "Desligado", "Off"), C("1", "Ligado", "On") };
static const Choice ch_aniso[] = {
    C("1", "Desligado", "Off"), C("2", "2x", "2x"), C("4", "4x", "4x"), C("8", "8x", "8x"),
    C("16", "16x", "16x") };
static const Choice ch_ui[] = { C("1", "1x", "1x"), C("2", "2x", "2x"), C("3", "3x", "3x") };
static const Choice ch_blur[] = {
    C("0", "Nenhum", "None"), C("1", "Baixo", "Low"), C("2", "Médio", "Medium"),
    C("3", "Alto", "High"), C("4", "Original", "Original") };
static const Choice ch_perf[] ={ C(NULL, "Desligado", "Off"), C("10", "A cada 10 s", "Every 10 s") };
static const Choice ch_lang[] = {
    C("en", "Inglês", "English"), C("fr", "Francês", "French"), C("de", "Alemão", "German"),
    C("es", "Espanhol", "Spanish"), C("it", "Italiano", "Italian") };
static const Choice ch_layout[] = {
    C("label", "Pela letra (A = A)", "By label (A = A)"),
    C("position", "Pela posição (B = A)", "By position (B = A)") };
static const Choice ch_volume[] = {
    C("0", "0%", "0%"), C("10", "10%", "10%"), C("20", "20%", "20%"), C("30", "30%", "30%"),
    C("40", "40%", "40%"), C("50", "50%", "50%"), C("60", "60%", "60%"), C("70", "70%", "70%"),
    C("80", "80%", "80%"), C("90", "90%", "90%"), C("100", "100%", "100%") };
#define N(a) ((int)(sizeof(a) / sizeof((a)[0])))

enum { TAB_PICTURE, TAB_PERF, TAB_GAME, TAB_N };
static const char *const s_tab_pt[TAB_N] = { "Imagem", "Desempenho", "Jogo" };
static const char *const s_tab_en[TAB_N] = { "Picture", "Performance", "Game" };

static Option s_opt[] = {
    { TAB_PICTURE, "RECOMP_GL_SCALE", "Resolução interna", "Internal resolution",
      "O jogo é desenhado nesta resolução. Mais alta = mais nítido e mais pesado.",
      "The game is drawn at this resolution. Higher = sharper and slower.",
      ch_scale, N(ch_scale), 0, 0, 1 },
    { TAB_PICTURE, "RECOMP_GL_UPSCALE", "Ampliação", "Upscaler",
      "FSR 1.0 amplia até a tela preservando as bordas; bilinear é o antigo.",
      "FSR 1.0 upscales to the screen keeping edges clean; bilinear is the old way.",
      ch_upscale, N(ch_upscale), 0, 0, 0 },
    { TAB_PICTURE, "RECOMP_GL_SHARPEN", "Nitidez", "Sharpness",
      "Realce de detalhes (CAS no bilinear, RCAS no FSR).",
      "Detail sharpening (CAS with bilinear, RCAS with FSR).",
      ch_sharp, N(ch_sharp), 5, 5, 1 },
    { TAB_PICTURE, "RECOMP_GL_FXAA", "Anti-aliasing (FXAA)", "Anti-aliasing (FXAA)",
      "Suaviza o serrilhado das bordas.", "Smooths jagged edges.",
      ch_onoff, N(ch_onoff), 1, 1, 1 },
    { TAB_PICTURE, "RECOMP_GL_ANISO", "Filtro anisotrópico", "Anisotropic filtering",
      "Texturas nítidas em ângulo (a pista ao longe). Valores altos pesam na GPU.",
      "Sharp textures at shallow angles (the road ahead). High values cost GPU.",
      ch_aniso, N(ch_aniso), 2, 2, 1 },
    { TAB_PICTURE, "RECOMP_GL_UI_SCALE", "Menus e HUD", "Menus and HUD",
      "Arte dos menus e do HUD redesenhada maior.", "Menu and HUD art redrawn larger.",
      ch_ui, N(ch_ui), 1, 1, 1 },
    { TAB_PICTURE, "RECOMP_GL_FILL", "Telas 4:3 em tela cheia", "4:3 screens full width",
      "Menus e vídeos 4:3 preenchem a largura da tela.", "4:3 menus and videos fill the width.",
      ch_onoff, N(ch_onoff), 1, 1, 1 },
    { TAB_PICTURE, "RECOMP_DK_BLUR", "Desfoque de velocidade", "Speed blur",
      "Intensidade do borrão ao correr (por ora só no DEKO3D). Original = como o jogo lê hoje.",
      "How much the picture streaks at speed (DEKO3D only for now). Original = as read today.",
      ch_blur, N(ch_blur), 2, 2, 1 },
    { TAB_PERF, "RECOMP_CULL", "Descartar fora da tela", "Skip off-screen draws",
      "O processador testa cada objeto antes de desenhar. Desligado pode ser mais rápido nas corridas.",
      "The CPU tests each object before drawing it. Off may be faster in races.",
      ch_onoff, N(ch_onoff), 1, 1, 1 },
    { TAB_PERF, "RECOMP_OSD", "FPS e temperatura na tela", "FPS and temperature on screen",
      "FPS, temperatura do chip e uso de CPU e GPU no canto (por ora só no DEKO3D).",
      "FPS, chip temperature and CPU / GPU load in the corner (DEKO3D only for now).",
      ch_onoff, N(ch_onoff), 0, 0, 1 },
    { TAB_PERF, "MC3_PERF", "Relatório de desempenho", "Performance report",
      "Grava no log onde o tempo de cada frame vai (para medir otimizações).",
      "Writes where each frame's time goes to the log (for measuring).",
      ch_perf, N(ch_perf), 0, 0, 0 },
    { TAB_PERF, "MC3_LOG_TIME", "Horário no log", "Log time stamps",
      "Horário em cada linha do log.", "A time stamp on each log line.",
      ch_onoff, N(ch_onoff), 0, 0, 1 },
    { TAB_GAME, "RECOMP_LANGUAGE", "Idioma do jogo", "Game language",
      "O idioma que o jogo lê do console (o disco USA tem só inglês).",
      "The language the game reads from the console (the USA disc is English only).",
      ch_lang, N(ch_lang), 0, 0, 0 },
    { TAB_GAME, "RECOMP_PAD_LAYOUT", "Botões", "Buttons",
      "A do Switch = A do Xbox, ou pela posição como num controle de Xbox.",
      "Switch A = Xbox A, or by position as on an Xbox pad.",
      ch_layout, N(ch_layout), 0, 0, 0 },
    { TAB_GAME, "RECOMP_RUMBLE", "Vibração", "Rumble", "", "",
      ch_onoff, N(ch_onoff), 1, 1, 1 },
    /* 50%: the game's own default (apu_xaudio2.c). At 100% the output
     * limiter holds every loud passage at its ceiling: the music sounds
     * crushed (Switch capture, 2026-12-10). */
    { TAB_GAME, "RECOMP_AUDIO_VOLUME", "Volume", "Volume",
      "Acima de 50% a música satura.", "Above 50% the music saturates.",
      ch_volume, N(ch_volume), 5, 5, 1 },
};
#define OPT_N N(s_opt)
enum { O_SCALE, O_UPSCALE, O_SHARPEN, O_FXAA, O_ANISO, O_UI };

/* Presets: the picture keys only; any other value shows "custom". */
typedef struct { const char *pt, *en, *dpt, *den; int scale, upscale, aniso, ui; } Preset;
static const Preset s_preset[] = {
    { "Desempenho", "Performance", "1x + FSR 1.0", "1x + FSR 1.0", 0, 1, 1, 0 },
    { "Equilibrado", "Balanced", "1.25x + FSR 1.0", "1.25x + FSR 1.0", 1, 1, 2, 1 },
    { "Qualidade", "Quality", "1.5x + FSR 1.0", "1.5x + FSR 1.0", 2, 1, 3, 1 },
};
#define PRESET_N N(s_preset)

static int preset_now(void)
{
    int i;
    for (i = 0; i < PRESET_N; i++)
        if (s_opt[O_SCALE].cur == s_preset[i].scale && s_opt[O_UPSCALE].cur == s_preset[i].upscale
                && s_opt[O_ANISO].cur == s_preset[i].aniso && s_opt[O_UI].cur == s_preset[i].ui)
            return i;
    return -1;
}

static void preset_apply(int i)
{
    s_opt[O_SCALE].cur = s_preset[i].scale;
    s_opt[O_UPSCALE].cur = s_preset[i].upscale;
    s_opt[O_ANISO].cur = s_preset[i].aniso;
    s_opt[O_UI].cur = s_preset[i].ui;
}

/* ── Files ────────────────────────────────────────────────────────────── */
static char s_dir[512];                        /* our folder, no trailing slash */
static char s_env_path[600], s_cfg_path[600];
#define MAX_ED 24                      /* test builds pile up beside the editions */
static char s_ed_path[MAX_ED][600], s_ed_name[MAX_ED][64];
static int  s_ed_n, s_ed_cur;

static void find_dir(int argc, char **argv)
{
    char *slash;
    /* LAUNCHER_FIXED_DIR: a launcher kept outside the game's folder (a private
     * test copy at sdmc:/switch/) still looks in sdmc:/switch/<dir>/. */
#ifdef LAUNCHER_FIXED_DIR
    if (0) {
#else
    if (argc > 0 && argv[0] && !strncmp(argv[0], "sdmc:/", 6)) {
#endif
        snprintf(s_dir, sizeof s_dir, "%s", argv[0]);
        slash = strrchr(s_dir, '/');
        if (slash) *slash = 0;
    } else {
        snprintf(s_dir, sizeof s_dir, "sdmc:/switch/" LAUNCHER_DIR);
    }
    snprintf(s_env_path, sizeof s_env_path, "%s/" LAUNCHER_APP "_env.txt", s_dir);
    snprintf(s_cfg_path, sizeof s_cfg_path, "%s/launcher.cfg", s_dir);
}

static int ed_cmp(const void *a, const void *b) { return strcmp((const char *)a, (const char *)b); }

/* The game's NROs here: <dir>-<edition>.nro (usa, eur, usa-vulkan, ...). */
static void find_editions(void)
{
    static char names[MAX_ED][64];
    const char *base = LAUNCHER_DIR "-";
    DIR *d = opendir(s_dir);
    struct dirent *e;
    int i, n = 0;
    size_t bl = strlen(base);
    if (!d)
        return;
    while ((e = readdir(d)) && n < MAX_ED) {
        size_t l = strlen(e->d_name);
        if (l > bl + 4 && !strncmp(e->d_name, base, bl) && !strcasecmp(e->d_name + l - 4, ".nro")
                && l - bl - 4 < sizeof names[0])
            snprintf(names[n++], sizeof names[0], "%.*s", (int)(l - bl - 4), e->d_name + bl);
    }
    closedir(d);
    qsort(names, (size_t)n, sizeof names[0], ed_cmp);
    for (i = 0; i < n; i++) {
        char *p;
        snprintf(s_ed_path[i], sizeof s_ed_path[i], "%s/%s%s.nro", s_dir, base, names[i]);
        snprintf(s_ed_name[i], sizeof s_ed_name[i], "%s", names[i]);
        for (p = s_ed_name[i]; *p; p++)
            if (*p >= 'a' && *p <= 'z' && (p == s_ed_name[i] || p[-1] != '-')) *p -= 32;
    }
    s_ed_n = n;
}

static void cfg_load(void)
{
    char line[128];
    FILE *f = fopen(s_cfg_path, "r");
    if (!f)
        return;
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (!strncmp(line, "language=", 9))
            s_lang = !strcmp(line + 9, "en");
        else if (!strncmp(line, "edition=", 8)) {
            int i;
            for (i = 0; i < s_ed_n; i++)
                if (!strcasecmp(s_ed_name[i], line + 8))
                    s_ed_cur = i;
        }
    }
    fclose(f);
}

static void cfg_save(void)
{
    FILE *f = fopen(s_cfg_path, "w");
    if (!f)
        return;
    fprintf(f, "language=%s\n", s_lang ? "en" : "pt");
    if (s_ed_n)
        fprintf(f, "edition=%s\n", s_ed_name[s_ed_cur]);
    fclose(f);
}

/* The settings file, line by line (kept as it is, but the keys we write). */
#define MAX_LINES 1024
static char *s_line[MAX_LINES];
static int s_line_n;

static int choice_index(const Option *o, const char *v)
{
    int i, best = -1;
    double dv = atof(v), bd = 1e9;
    for (i = 0; i < o->n; i++) {
        if (!o->ch[i].val)
            continue;
        if (!strcasecmp(o->ch[i].val, v))
            return i;
        if (o->numeric && fabs(atof(o->ch[i].val) - dv) < bd) {
            bd = fabs(atof(o->ch[i].val) - dv);
            best = i;
        }
    }
    return best;
}

static void env_load(void)
{
    char buf[1024];
    FILE *f = fopen(s_env_path, "r");
    int i;
    for (i = 0; i < OPT_N; i++)
        s_opt[i].cur = s_opt[i].def;
    if (!f)
        return;
    while (s_line_n < MAX_LINES && fgets(buf, sizeof buf, f)) {
        char *eq;
        buf[strcspn(buf, "\r\n")] = 0;
        s_line[s_line_n++] = strdup(buf);
        if (buf[0] == '#' || !(eq = strchr(buf, '=')))
            continue;
        *eq = 0;
        for (i = 0; i < OPT_N; i++)
            if (!strcmp(buf, s_opt[i].key)) {
                int k = eq[1] ? choice_index(&s_opt[i], eq + 1) : -1;
                if (k < 0) {
                    /* set but empty or unknown: an "unset" choice if there is one */
                    int j;
                    for (j = 0; j < s_opt[i].n; j++)
                        if (!s_opt[i].ch[j].val && eq[1]) k = j;
                    if (k < 0) k = s_opt[i].def;
                }
                if (!eq[1]) {               /* KEY= : set, empty (MC3_PERF= means on) */
                    int j;
                    for (j = 0; j < s_opt[i].n; j++)
                        if (s_opt[i].ch[j].val) { k = j; break; }
                }
                s_opt[i].cur = k;
            }
    }
    fclose(f);
}

/* Is line l this key, set ("KEY=") or as the template shows it ("#KEY=")? */
static int line_is(const char *l, const char *key, int commented)
{
    size_t n = strlen(key);
    if (commented) {
        if (l[0] != '#') return 0;
        l++;
    }
    return !strncmp(l, key, n) && l[n] == '=';
}

static int env_save(void)
{
    char tmp[640];
    FILE *f;
    int i, j, done[64] = { 0 };
    snprintf(tmp, sizeof tmp, "%s.new", s_env_path);
    f = fopen(tmp, "w");
    if (!f)
        return 0;
    if (!s_line_n)
        fprintf(f, "# " LAUNCHER_APP "_env.txt -- the game's settings (KEY=VALUE).\n"
                   "# The launcher writes the keys it shows; other lines are kept.\n");
    for (j = 0; j < s_line_n; j++) {
        const char *l = s_line[j];
        int hit = -1;
        for (i = 0; i < OPT_N && hit < 0; i++) {
            if (line_is(l, s_opt[i].key, 0))
                hit = i;
            else if (line_is(l, s_opt[i].key, 1)) {
                /* the template's line: ours goes here, unless the key is set elsewhere */
                int k, set = 0;
                for (k = 0; k < s_line_n; k++)
                    if (line_is(s_line[k], s_opt[i].key, 0)) set = 1;
                if (!set) hit = i;
            }
        }
        if (hit >= 0) {
            const Choice *c = &s_opt[hit].ch[s_opt[hit].cur];
            if (done[hit])
                continue;                   /* a second setting of it: dropped */
            done[hit] = 1;
            if (c->val) fprintf(f, "%s=%s\n", s_opt[hit].key, c->val);
            else        fprintf(f, "#%s=\n", s_opt[hit].key);
        } else {
            fprintf(f, "%s\n", l);
        }
    }
    for (i = 0; i < OPT_N; i++)
        if (!done[i] && s_opt[i].ch[s_opt[i].cur].val)
            fprintf(f, "%s=%s\n", s_opt[i].key, s_opt[i].ch[s_opt[i].cur].val);
    if (fclose(f) != 0)
        return 0;
    remove(s_env_path);
    return rename(tmp, s_env_path) == 0;
}

/* ── Drawing ─────────────────────────────────────────────────────────── */
static uint32_t *s_px;                         /* W x H, RGBA8888 little-endian: 0xAABBGGRR */
static FT_Library s_ft;
static FT_Face s_font, s_font_ext;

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

/* A rectangle with rounded corners of radius r (anti-aliased edge). */
static void rrect(int x, int y, int w, int h, int r, uint32_t c, int a)
{
    int i, j;
    for (j = 0; j < h; j++) {
        int yy = y + j;
        if (yy < 0 || yy >= H) continue;
        for (i = 0; i < w; i++) {
            int xx = x + i, k = a;
            float dx = 0, dy = 0;
            if (xx < 0 || xx >= W) continue;
            if (i < r) dx = (float)(r - i) - 0.5f;
            else if (i >= w - r) dx = (float)(i - (w - r)) + 0.5f;
            if (j < r) dy = (float)(r - j) - 0.5f;
            else if (j >= h - r) dy = (float)(j - (h - r)) + 0.5f;
            if (dx > 0 && dy > 0) {
                float d = sqrtf(dx * dx + dy * dy) - (float)r;
                if (d > 0.5f) continue;
                if (d > -0.5f) k = (int)((float)a * (0.5f - d));
            }
            blend(&s_px[yy * W + xx], c, k);
        }
    }
}

static void background(void)
{
    int x, y;
    for (y = 0; y < H; y++) {
        float t = (float)y / H;
        int r = (int)(8 + 10 * t), g = (int)(8 + 4 * t), b = (int)(22 + 18 * (1 - t));
        uint32_t c = rgb(r, g, b);
        for (x = 0; x < W; x++)
            s_px[y * W + x] = c;
    }
    /* neon streaks, like city lights at speed */
    for (y = 0; y < H; y++)
        for (x = 0; x < W; x++) {
            float u = (float)(x - y * 2 + 400) / 900.0f;
            float s1 = expf(-((u - 0.62f) * (u - 0.62f)) * 900.0f);
            float s2 = expf(-((u - 0.70f) * (u - 0.70f)) * 2500.0f);
            float fade = (float)y / H;
            if (s1 > 0.01f) blend(&s_px[y * W + x], rgb(255, 40, 140), (int)(70 * s1 * fade));
            if (s2 > 0.01f) blend(&s_px[y * W + x], rgb(40, 200, 255), (int)(60 * s2 * fade));
        }
    rect(0, 0, W, 96, rgb(0, 0, 0), 90);
    rect(0, 96, W, 2, rgb(255, 40, 140), 200);
    rect(0, H - 64, W, 64, rgb(0, 0, 0), 120);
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

/* Draws (or with draw = 0 only measures) text at baseline y; returns its width. */
static int text_run(int x, int y, int size, uint32_t col, int alpha, const char *s, int draw)
{
    int pen = x;
    while (*s) {
        uint32_t cp = utf8(&s);
        FT_Face f = (cp >= 0xE000 && cp < 0xF900 && s_font_ext) ? s_font_ext : s_font;
        FT_GlyphSlot g;
        if (!f) break;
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
                        blend(&s_px[py * W + px], col, a * alpha / 255);
                }
        }
        pen += (int)(g->advance.x >> 6);
    }
    return pen - x;
}
#define text(x, y, sz, c, s) text_run((x), (y), (sz), (c), 255, (s), 1)
static int text_w(int size, const char *s) { return text_run(0, 0, size, 0, 0, s, 0); }
static void text_r(int xr, int y, int size, uint32_t c, const char *s) { text(xr - text_w(size, s), y, size, c, s); }

/* Word-wrapped text in a column of width w. */
static void text_wrap(int x, int y, int w, int size, int lh, uint32_t c, const char *s)
{
    char line[256] = "", word[128];
    while (*s) {
        int n = 0;
        while (*s == ' ') s++;
        while (*s && *s != ' ' && n < (int)sizeof word - 1) word[n++] = *s++;
        word[n] = 0;
        if (!n) break;
        {
            char tryl[256];
            snprintf(tryl, sizeof tryl, "%s%s%s", line, line[0] ? " " : "", word);
            if (line[0] && text_w(size, tryl) > w) {
                text(x, y, size, c, line);
                y += lh;
                snprintf(line, sizeof line, "%s", word);
            } else {
                snprintf(line, sizeof line, "%s", tryl);
            }
        }
    }
    if (line[0]) text(x, y, size, c, line);
}

/* Button glyphs of the Nintendo extension font. */
#define G_A  "\xee\x83\xa0"   /* U+E0E0 */
#define G_B  "\xee\x83\xa1"
#define G_X  "\xee\x83\xa2"
#define G_Y  "\xee\x83\xa3"
#define G_L  "\xee\x83\xa4"
#define G_R  "\xee\x83\xa5"
#define G_ZL "\xee\x83\xa6"
#define G_ZR "\xee\x83\xa7"
#define G_PLUS "\xee\x83\xaf"
#define G_DPAD "\xee\x83\xaa" /* U+E0EA */

/* ── The screen ──────────────────────────────────────────────────────── */
static int s_tab, s_row;                      /* row within the tab's options */
static char s_msg[160];
static int s_msg_frames;
static int s_dirty_opts;

static int tab_rows(int tab, int *idx)
{
    int i, n = 0;
    for (i = 0; i < OPT_N; i++)
        if (s_opt[i].tab == tab) idx[n++] = i;
    return n;
}

#if defined(LAUNCHER_PUBLIC) && !defined(LAUNCHER_UPDATE_REPO)
#error "the public launcher is the updater: give UPDATE_REPO"
#endif

static void draw_screen(void)
{
    static const uint32_t pink = 0xFF8C28FFu, cyan = 0xFFFFC828u;
    uint32_t white = rgb(240, 240, 248), grey = rgb(150, 150, 170), dim = rgb(95, 95, 115);
    int idx[32], n, i, pr = preset_now();
    char buf[128];
    background();

    /* header */
    text(48, 52, 40, white, LAUNCHER_TITLE);
    text(50, 82, 20, rgb(255, 60, 150), LAUNCHER_SUBTITLE);
    {
        time_t t = time(NULL);
        struct tm *tm = localtime(&t);
        u32 bat = 0;
        snprintf(buf, sizeof buf, "%02d:%02d", tm ? tm->tm_hour : 0, tm ? tm->tm_min : 0);
        text_r(W - 48, 50, 28, white, buf);
        if (R_SUCCEEDED(psmGetBatteryChargePercentage(&bat))) {
            snprintf(buf, sizeof buf, "%u%%", (unsigned)bat);
            text_r(W - 48, 80, 18, grey, buf);
        }
        snprintf(buf, sizeof buf, "v%s", LAUNCHER_VERSION);
        text_r(W - 140, 80, 18, dim, buf);
    }

    /* left: presets and edition */
    text(48, 140, 18, grey, T("PERFIL", "PROFILE"));
    text_r(560, 140, 18, dim, G_L " / " G_R);
    for (i = 0; i < PRESET_N; i++) {
        int y = 156 + i * 104, sel = pr == i;
        rrect(48, y, 512, 92, 14, sel ? rgb(60, 20, 60) : rgb(20, 20, 36), sel ? 235 : 200);
        if (sel) {
            rrect(48, y, 6, 92, 3, rgb(255, 40, 140), 255);
            rect(54, y, 506, 1, rgb(255, 40, 140), 120);
        }
        text(80, y + 40, 28, sel ? white : grey, T(s_preset[i].pt, s_preset[i].en));
        text(80, y + 72, 20, sel ? rgb(120, 220, 255) : dim, T(s_preset[i].dpt, s_preset[i].den));
        if (sel)
            text_r(540, y + 40, 22, rgb(255, 60, 150), T("ATIVO", "ACTIVE"));
    }
    if (pr < 0) {
        rrect(48, 156 + 3 * 104, 512, 48, 12, rgb(40, 34, 10), 220);
        text(80, 156 + 3 * 104 + 32, 20, rgb(255, 210, 90), T("Personalizado: ajustes feitos à mão",
                                                                "Custom: settings changed by hand"));
    }
    {
        int y = 560;
        text(48, y, 18, grey, T("EDIÇÃO", "EDITION"));
        text_r(560, y, 18, dim, G_Y);
        rrect(48, y + 12, 512, 56, 12, rgb(20, 20, 36), 200);
        if (s_ed_n)
            snprintf(buf, sizeof buf, "%s  (%d/%d)", s_ed_name[s_ed_cur], s_ed_cur + 1, s_ed_n);
        else
            snprintf(buf, sizeof buf, "%s", T("Nenhum " LAUNCHER_DIR "-*.nro nesta pasta",
                                              "No " LAUNCHER_DIR "-*.nro in this folder"));
        text(80, y + 50, 24, s_ed_n ? white : rgb(255, 120, 120), buf);
    }

    /* right: tabs and options */
    {
        int x0 = 600, x = x0;
        for (i = 0; i < TAB_N; i++) {
            const char *name = T(s_tab_pt[i], s_tab_en[i]);
            int w = text_w(24, name) + 40;
            int sel = i == s_tab;
            rrect(x, 116, w, 44, 12, sel ? rgb(255, 40, 140) : rgb(20, 20, 36), sel ? 235 : 180);
            text(x + 20, 146, 24, sel ? white : grey, name);
            x += w + 10;
        }
        text_r(W - 48, 146, 18, dim, G_ZL " / " G_ZR);
        n = tab_rows(s_tab, idx);
        if (s_row >= n) s_row = n - 1;
        for (i = 0; i < n; i++) {
            Option *o = &s_opt[idx[i]];
            int y = 176 + i * 56, sel = i == s_row;
            const char *v = T(o->ch[o->cur].pt, o->ch[o->cur].en);
            rrect(x0, y, W - 48 - x0, 48, 10, sel ? rgb(40, 30, 70) : rgb(18, 18, 32), sel ? 235 : 170);
            if (sel) rrect(x0, y, 4, 48, 2, rgb(40, 200, 255), 255);
            text(x0 + 20, y + 32, 22, sel ? white : grey, T(o->pt, o->en));
            if (sel) {
                snprintf(buf, sizeof buf, "\xe2\x97\x80  %s  \xe2\x96\xb6", v);   /* ◀ v ▶ */
                text_r(W - 68, y + 32, 22, rgb(120, 220, 255), buf);
            } else {
                text_r(W - 68, y + 32, 22, o->cur == o->def ? grey : white, v);
            }
        }
        if (n > 0 && s_opt[idx[s_row]].hint_pt[0]) {
            int y = 176 + n * 56 + 16;
            text_wrap(x0 + 4, y + 20, W - 48 - x0 - 8, 18, 26, grey,
                      T(s_opt[idx[s_row]].hint_pt, s_opt[idx[s_row]].hint_en));
        }
    }

    /* footer */
    {
        int x = 48, y = H - 24;
        const char *items[][2] = {
            { G_A, T("Jogar", "Play") }, { G_X, T("Padrão", "Defaults") },
            { G_PLUS, T("Salvar e sair", "Save and quit") }, { G_DPAD, T("Ajustar", "Adjust") },
            { "-", T("English", "Português") } };
        for (i = 0; i < 5; i++) {
            x += text(x, y, 24, white, items[i][0]) + 8;
            x += text(x, y, 20, grey, items[i][1]) + 32;
        }
        if (s_msg_frames > 0)
            text_r(W - 48, y, 20, rgb(255, 210, 90), s_msg);
    }
    (void)pink; (void)cyan;
}

static void message(const char *m)
{
    snprintf(s_msg, sizeof s_msg, "%s", m);
    s_msg_frames = 180;
}

/* ── Main ─────────────────────────────────────────────────────────────── */
/* ── The updater (public build, LAUNCHER_UPDATE_REPO) ─────────────────────
 *
 * Before the game starts: the newest release of LAUNCHER_UPDATE_REPO on
 * GitHub (api.github.com, releases/latest), its tag against the version
 * installed here (version.txt beside us, else LAUNCHER_VERSION). A newer
 * one is offered; A downloads every file of this folder that the release
 * has (<dir>-<edition>.nro, dkshaders.bin, <dir>.nro: this launcher), each to .part,
 * checked against the release's size, then put in place. No network, no
 * answer within a few seconds, or anything else wrong: the game starts as
 * it is. TLS is the console's own (devkitPro's curl over the ssl service),
 * with its own trusted certificates. */
#ifdef LAUNCHER_UPDATE_REPO
#include <curl/curl.h>
#include <ctype.h>

#define UPD_AGENT "mcdub3-nx-updater"

static Framebuffer *s_ufb;
static char s_ver_path[600];

static void present(void)
{
    u32 stride;
    int i;
    u8 *dst = framebufferBegin(s_ufb, &stride);
    for (i = 0; i < H; i++)
        memcpy(dst + (size_t)i * stride, s_px + (size_t)i * W, (size_t)W * 4);
    framebufferEnd(s_ufb);
}

/* The update screen: a title, a line under it, a bar (pct >= 0). */
static void update_screen(const char *l1, const char *l2, int pct)
{
    uint32_t white = rgb(240, 240, 248), grey = rgb(150, 150, 170), dim = rgb(60, 60, 78);
    background();
    text(48, 52, 40, white, LAUNCHER_TITLE);
    text(50, 82, 20, rgb(255, 60, 150), LAUNCHER_SUBTITLE);
    text(96, 320, 34, white, l1);
    if (l2)
        text_wrap(96, 372, W - 192, 22, 32, grey, l2);
    if (pct >= 0) {
        int bw = W - 192, fw = bw * (pct > 100 ? 100 : pct) / 100;
        rrect(96, 470, bw, 24, 12, dim, 255);
        if (fw >= 24)
            rrect(96, 470, fw, 24, 12, rgb(255, 60, 150), 255);
    }
    present();
}

/* Numbers in a version ("v1.2.0", "1.2"), compared one by one. */
static int ver_cmp(const char *a, const char *b)
{
    int i;
    for (i = 0; i < 4; i++) {
        long x = 0, y = 0;
        while (*a && !isdigit((unsigned char)*a)) a++;
        while (*b && !isdigit((unsigned char)*b)) b++;
        while (isdigit((unsigned char)*a)) x = x * 10 + (*a++ - '0');
        while (isdigit((unsigned char)*b)) y = y * 10 + (*b++ - '0');
        if (x != y)
            return x < y ? -1 : 1;
    }
    return 0;
}

typedef struct { char *p; size_t n, cap; } UpdBuf;

static size_t upd_mem(void *d, size_t sz, size_t nm, void *u)
{
    UpdBuf *b = u;
    size_t k = sz * nm;
    if (b->n + k + 1 > b->cap) {
        size_t c = (b->n + k + 1) * 2;
        char *q = c <= (4u << 20) ? realloc(b->p, c) : NULL;
        if (!q)
            return 0;                    /* over 4 MB: not the answer we want */
        b->p = q;
        b->cap = c;
    }
    memcpy(b->p + b->n, d, k);
    b->n += k;
    b->p[b->n] = 0;
    return k;
}

static CURL *upd_easy(const char *url)
{
    CURL *c = curl_easy_init();
    if (!c)
        return NULL;
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_USERAGENT, UPD_AGENT);
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 6L);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_FAILONERROR, 1L);
    return c;
}

/* The string value after "key": in s, from p on. */
static const char *json_str(const char *p, const char *key, char *out, size_t cap)
{
    char k[64];
    size_t n = 0;
    snprintf(k, sizeof k, "\"%s\"", key);
    if (!(p = strstr(p, k)))
        return NULL;
    p += strlen(k);
    while (*p == ' ' || *p == ':' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    if (*p != '"')
        return NULL;
    for (p++; *p && *p != '"' && n + 1 < cap; p++)
        out[n++] = *p == '\\' && p[1] ? *++p : *p;
    out[n] = 0;
    return p;
}

static long long json_num(const char *p, const char *key)
{
    char k[64];
    snprintf(k, sizeof k, "\"%s\"", key);
    if (!(p = strstr(p, k)))
        return -1;
    p += strlen(k);
    while (*p == ' ' || *p == ':') p++;
    return isdigit((unsigned char)*p) ? strtoll(p, NULL, 10) : -1;
}

/* The asset called name in the release: its URL and size. */
static int asset_of(const char *json, const char *name, char *url, size_t cap, long long *size)
{
    const char *a = strstr(json, "\"assets\"");
    char v[256];
    while (a && (a = json_str(a, "name", v, sizeof v))) {
        if (!strcmp(v, name)) {
            const char *u = json_str(a, "browser_download_url", url, cap);
            *size = json_num(a, "size");
            return u && *size > 0;
        }
    }
    return 0;
}

typedef struct { FILE *f; long long got, size; const char *what; int pct; } UpdFile;

static size_t upd_file(void *d, size_t sz, size_t nm, void *u)
{
    UpdFile *f = u;
    size_t k = fwrite(d, sz, nm, f->f) * sz;
    f->got += (long long)k;
    return k;
}

static int upd_progress(void *u, curl_off_t dt, curl_off_t dn, curl_off_t ut, curl_off_t un)
{
    UpdFile *f = u;
    int pct = f->size > 0 ? (int)(f->got * 100 / f->size) : 0;
    if (!appletMainLoop())
        return 1;                        /* the console is closing us */
    if (pct != f->pct) {
        char l2[160];
        f->pct = pct;
        snprintf(l2, sizeof l2, "%s: %lld de %lld MB", f->what,
                 f->got >> 20, f->size >> 20);
        update_screen("Baixando a atualização...", l2, pct);
    }
    return 0;
}

/* url -> path, through path.part; 1 if it arrived whole and is in place. */
static int upd_download(const char *url, const char *path, long long size, const char *what)
{
    char part[700];
    static char vbuf[256 << 10];
    UpdFile f = { NULL, 0, size, what, -1 };
    CURL *c;
    CURLcode r;
    snprintf(part, sizeof part, "%s.part", path);
    if (!(f.f = fopen(part, "wb")))
        return 0;
    setvbuf(f.f, vbuf, _IOFBF, sizeof vbuf);
    if (!(c = upd_easy(url))) {
        fclose(f.f);
        remove(part);
        return 0;
    }
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, upd_file);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &f);
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, upd_progress);
    curl_easy_setopt(c, CURLOPT_XFERINFODATA, &f);
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1024L);   /* stalled 20 s: give up */
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 20L);
    r = curl_easy_perform(c);
    curl_easy_cleanup(c);
    if (fclose(f.f) != 0 || r != CURLE_OK || f.got != size) {
        remove(part);
        return 0;
    }
    remove(path);
    return rename(part, path) == 0;
}

static void ver_installed(char *out, size_t cap)
{
    FILE *f = fopen(s_ver_path, "r");
    snprintf(out, cap, "%s", LAUNCHER_VERSION);
    if (f) {
        char b[64];
        if (fgets(b, sizeof b, f)) {
            b[strcspn(b, "\r\n \t")] = 0;
            if (b[0])
                snprintf(out, cap, "%s", b);
        }
        fclose(f);
    }
}

/* Wait for A (1) or B (0). */
static int ask(PadState *pad)
{
    while (appletMainLoop()) {
        u64 d;
        padUpdate(pad);
        d = padGetButtonsDown(pad);
        if (d & HidNpadButton_A) return 1;
        if (d & (HidNpadButton_B | HidNpadButton_Plus)) return 0;
        svcSleepThread(16000000);
    }
    return 0;
}

static void update_run(Framebuffer *fb, PadState *pad)
{
    char have[64], tag[64], l2[300];
    UpdBuf js = { 0 };
    NifmInternetConnectionStatus st;
    CURL *c;
    int ok = 1, any = 0, i;

    s_ufb = fb;
    snprintf(s_ver_path, sizeof s_ver_path, "%s/version.txt", s_dir);
    ver_installed(have, sizeof have);
    update_screen("Procurando atualização...", NULL, -1);

    if (R_FAILED(nifmInitialize(NifmServiceType_User)))
        return;
    if (R_FAILED(nifmGetInternetConnectionStatus(NULL, NULL, &st))
            || st != NifmInternetConnectionStatus_Connected) {
        nifmExit();
        return;                          /* offline: play as it is */
    }
    if (R_FAILED(socketInitializeDefault())) {
        nifmExit();
        return;
    }
    sslInitialize(3);
    curl_global_init(CURL_GLOBAL_DEFAULT);

    if ((c = upd_easy("https://api.github.com/repos/" LAUNCHER_UPDATE_REPO "/releases/latest"))) {
        curl_easy_setopt(c, CURLOPT_TIMEOUT, 12L);
        curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, upd_mem);
        curl_easy_setopt(c, CURLOPT_WRITEDATA, &js);
        if (curl_easy_perform(c) != CURLE_OK) {
            free(js.p);
            js.p = NULL;
        }
        curl_easy_cleanup(c);
    }
    if (!js.p || !json_str(js.p, "tag_name", tag, sizeof tag) || ver_cmp(tag, have) <= 0)
        goto out;                        /* no answer, or nothing newer */

    snprintf(l2, sizeof l2, "Você tem a v%s.   " G_A " Atualizar     " G_B " Jogar sem atualizar",
             have[0] == 'v' ? have + 1 : have);
    {
        char l1[128];
        snprintf(l1, sizeof l1, "Nova versão disponível: %s", tag);
        update_screen(l1, l2, -1);
    }
    if (!ask(pad))
        goto out;

    /* the game's files first (its NROs here, the shader pack), this
     * launcher last, then the version */
    for (i = 0; i <= s_ed_n + 1 && ok; i++) {
        char name[128], url[1024], path[700];
        const char *what = "O jogo";
        long long size;
        if (i < s_ed_n) {
            const char *b = strrchr(s_ed_path[i], '/');
            snprintf(name, sizeof name, "%s", b ? b + 1 : s_ed_path[i]);
            snprintf(path, sizeof path, "%s", s_ed_path[i]);
        } else if (i == s_ed_n) {
            snprintf(name, sizeof name, "dkshaders.bin");
            snprintf(path, sizeof path, "%s/dkshaders.bin", s_dir);
            what = "Os shaders";
        } else {
            snprintf(name, sizeof name, LAUNCHER_DIR ".nro");
            snprintf(path, sizeof path, "%s/" LAUNCHER_DIR ".nro", s_dir);
            what = "O launcher";
        }
        if (!asset_of(js.p, name, url, sizeof url, &size))
            continue;                    /* not in this release */
        any = 1;
        ok = upd_download(url, path, size, what);
    }
    if (ok && any) {
        FILE *f = fopen(s_ver_path, "w");
        if (f) {
            fprintf(f, "%s\n", tag);
            fclose(f);
        }
        snprintf(l2, sizeof l2, "Atualizado para %s.", tag);
        update_screen("Pronto!", l2, 100);
        svcSleepThread(1500000000ull);
    } else {
        update_screen("Não deu para atualizar.",
                      "O jogo abre na versão que já está no cartão. Tente de novo na próxima vez.", -1);
        svcSleepThread(3500000000ull);
    }
out:
    free(js.p);
    curl_global_cleanup();
    sslExit();
    socketExit();
    nifmExit();
}
#endif

int main(int argc, char **argv)
{
    Framebuffer fb;
    PadState pad;
    PlFontData std, ext;
    int quit = 0, play = 0, dirty = 1, i, last_min = -1;
    int held_frames = 0;
    u64 held_dir = 0;

    find_dir(argc, argv);
    find_editions();
    for (i = 0; i < s_ed_n; i++)                  /* default: usa, else the first */
        if (!strcasecmp(s_ed_name[i], "usa")) { s_ed_cur = i; break; }
    cfg_load();
    env_load();

    s_px = malloc((size_t)W * H * 4);
    framebufferCreate(&fb, nwindowGetDefault(), W, H, PIXEL_FORMAT_RGBA_8888, 2);
    framebufferMakeLinear(&fb);
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    padInitializeDefault(&pad);
    psmInitialize();
    plInitialize(PlServiceType_User);
    FT_Init_FreeType(&s_ft);
    if (R_SUCCEEDED(plGetSharedFontByType(&std, PlSharedFontType_Standard)))
        FT_New_Memory_Face(s_ft, std.address, std.size, 0, &s_font);
    if (R_SUCCEEDED(plGetSharedFontByType(&ext, PlSharedFontType_NintendoExt)))
        FT_New_Memory_Face(s_ft, ext.address, ext.size, 0, &s_font_ext);
#ifdef LAUNCHER_PUBLIC
    /* The release: no options here (the game's own menu, + and R, has
     * them); look for an update, then start the game. */
    update_run(&fb, &pad);
    if (s_ed_n && envHasNextLoad()) {
        play = 1;
    } else {
        update_screen(s_ed_n ? "Abra pelo ícone do jogo no menu inicial."
                             : "O jogo não está nesta pasta.",
                      s_ed_n ? G_B " Sair"
                             : "Coloque o " LAUNCHER_DIR "-usa.nro em sdmc:/switch/" LAUNCHER_DIR "/.   " G_B " Sair", -1);
        ask(&pad);
    }
    quit = 1;
    (void)env_save;                      /* the release keeps the game's settings as they are */
    (void)cfg_save;
#else
    if (!envHasNextLoad())
        message(T("Abra pelo hbmenu para poder iniciar o jogo.", "Open from hbmenu to start the game."));
#endif

    while (appletMainLoop() && !quit) {
        u64 down, held;
        int idx[32], n = tab_rows(s_tab, idx), step = 0;
        padUpdate(&pad);
        down = padGetButtonsDown(&pad);
        held = padGetButtons(&pad);

        /* repeat for the d-pad and stick after 20 frames, every 5 */
        {
            u64 dirs = held & (HidNpadButton_AnyUp | HidNpadButton_AnyDown | HidNpadButton_AnyLeft | HidNpadButton_AnyRight);
            if (dirs && dirs == held_dir) {
                if (++held_frames > 20 && held_frames % 5 == 0) down |= dirs;
            } else {
                held_frames = 0;
            }
            held_dir = dirs;
        }

        if (down & HidNpadButton_AnyUp)   { s_row = (s_row + n - 1) % n; dirty = 1; }
        if (down & HidNpadButton_AnyDown) { s_row = (s_row + 1) % n; dirty = 1; }
        if (down & HidNpadButton_AnyLeft)  step = -1;
        if (down & HidNpadButton_AnyRight) step = 1;
        if (step && n > 0) {
            Option *o = &s_opt[idx[s_row]];
            o->cur = (o->cur + step + o->n) % o->n;
            s_dirty_opts = dirty = 1;
        }
        if (down & HidNpadButton_ZL) { s_tab = (s_tab + TAB_N - 1) % TAB_N; s_row = 0; dirty = 1; }
        if (down & HidNpadButton_ZR) { s_tab = (s_tab + 1) % TAB_N; s_row = 0; dirty = 1; }
        if (down & (HidNpadButton_L | HidNpadButton_R)) {
            int p = preset_now();
            if (p < 0) p = (down & HidNpadButton_R) ? 0 : PRESET_N - 1;
            else p = (p + ((down & HidNpadButton_R) ? 1 : PRESET_N - 1)) % PRESET_N;
            preset_apply(p);
            s_dirty_opts = dirty = 1;
        }
        if ((down & HidNpadButton_Y) && s_ed_n > 1) { s_ed_cur = (s_ed_cur + 1) % s_ed_n; dirty = 1; }
        if (down & HidNpadButton_X) {
            for (i = 0; i < OPT_N; i++) s_opt[i].cur = s_opt[i].def;
            s_dirty_opts = dirty = 1;
            message(T("Padrões restaurados", "Defaults restored"));
        }
        if (down & HidNpadButton_Minus) { s_lang = !s_lang; dirty = 1; }
        if (down & HidNpadButton_A) {
            if (!s_ed_n)
                message(T("Nenhuma edição do jogo nesta pasta", "No edition of the game in this folder"));
            else if (!envHasNextLoad())
                message(T("Abra pelo hbmenu para poder iniciar o jogo.", "Open from hbmenu to start the game."));
            else
                play = quit = 1;
            dirty = 1;
        }
        if (down & (HidNpadButton_Plus | HidNpadButton_B))
            quit = 1;

        {
            time_t t = time(NULL);
            struct tm *tm = localtime(&t);
            if (tm && tm->tm_min != last_min) { last_min = tm->tm_min; dirty = 1; }
        }
        if (s_msg_frames > 0 && --s_msg_frames == 0) dirty = 1;

        if (dirty && !quit) {
            u32 stride;
            u8 *dst = framebufferBegin(&fb, &stride);
            draw_screen();
            for (i = 0; i < H; i++)
                memcpy(dst + (size_t)i * stride, s_px + (size_t)i * W, (size_t)W * 4);
            framebufferEnd(&fb);
            dirty = 0;
        } else {
            svcSleepThread(16000000);
        }
    }

#ifndef LAUNCHER_PUBLIC
    if (s_dirty_opts || play || !s_line_n)
        env_save();
    cfg_save();
#endif
    if (play) {
        char args[700];
        snprintf(args, sizeof args, "\"%s\"", s_ed_path[s_ed_cur]);
        envSetNextLoad(s_ed_path[s_ed_cur], args);
    }

    if (s_font) FT_Done_Face(s_font);
    if (s_font_ext) FT_Done_Face(s_font_ext);
    FT_Done_FreeType(s_ft);
    plExit();
    psmExit();
    framebufferClose(&fb);
    free(s_px);
    return 0;
}
