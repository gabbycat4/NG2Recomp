/*
 * ng2_extras.c - Ninja Gaiden II's additions to the NESRecomp cycle host
 * (cyc_host_extras.h).
 *
 * Presentation and observation only: nothing here changes what the emulated
 * machine does. Features are added one at a time, each with an Off setting.
 *
 *   Edge crop     config.ini [Game] OverscanTop/Bottom/Left/Right (default 8
 *                 each), --overscan T,B,L,R for one run. Menu: Picture.
 *
 *   No flicker    [Game] NoSpriteLimit (default 1): the NES draws at most 8
 *                 sprites per line and the game takes turns when more share
 *                 a line. This redraws the picture from the background and
 *                 every sprite in OAM, every frame (the mask comes from OAM,
 *                 never from comparing colours). [Game] SpriteOrder: where
 *                 two overlap, 0 the game's OAM order (it rotates every
 *                 frame), 1 (default) lower on screen in front, ties by X,
 *                 tile and attributes, never by slot.
 *
 *   Flash limit   [Game] FlashLimit: lightning makes the background flash
 *                 black -> white in bursts (3 x 6 frames, then ~30 frames,
 *                 every ~5.5 s). A flash = in one frame a few background
 *                 colours (5 of 13 or fewer) jump 2+ brightness steps up,
 *                 while the rest stay (a screen loading in changes nearly
 *                 all of them, so it is left alone). While it lasts, those
 *                 colours are drawn as a mix of their colour before the
 *                 flash and the flash colour: 0 off (as the game), 1
 *                 (default) gentle glow (rises over ~6 frames to 45%,
 *                 fades over ~12), 2 soft (25% at once), 3 none (no flash).
 *                 Cinema scenes are never changed.
 *
 *   Picture size  [Game] PresentScale (default 4): the picture is always
 *                 drawn at this many times the NES size (constant, so the
 *                 window never changes size when features change).
 *
 *   --scroll-log FILE  One line per frame: the screen's scroll BANDS. A band
 *                      is a run of lines that continue one picture (same X,
 *                      next row); a new band starts at every mid-frame scroll
 *                      split: the HUD at the top, and the train stage's
 *                      layers if it has them. Each band is "line:x,y" (the
 *                      first line, its scroll X 0-511 and Y 0-479), or
 *                      "line:off" where the background is switched off.
 *                      Then sprites on screen and the busiest line's count.
 *   --oam-log FILE     The frame's 64 OAM entries (Y tile attr X, hex).
 *   --ppu-log FILE     Per frame: the 32 palette bytes (flashes, lightning),
 *                      a checksum of each 1 KB CHR window $0000-$1FFF as the
 *                      frame ended (which banks animate), and every line
 *                      where the background/sprite pattern table, 8x16
 *                      sprites or $2001 changed from the line above.
 *                      The scroll log also checks the redrawn picture: on
 *                      lines with 8 sprites or fewer, drawn in the game's
 *                      order, it must match the NES's own picture exactly
 *                      ("check" = mismatched pixels / lines compared). A
 *                      mismatch means the sprites' CHR changed mid-frame.
 */
#include "cyc_host_extras.h"
#include "cyc_core.h"
#include "cyc_render.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    NES_W = 256,
    NES_H = 240,
    SCROLL_H = 480,      /* background Y, 0-479 (lower nametables from 240) */
    MAX_BANDS = 32,      /* written per frame; more are counted, not listed */
    CROP_MAX = 64,
    SCALE_MAX = 6,
};

static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

/* ---- settings ---- */
typedef struct { int top, bottom, left, right; } Crop;
#define NG2_DEFAULT_CROP { 8, 8, 8, 8 }
static Crop s_crop_saved = NG2_DEFAULT_CROP, s_crop = NG2_DEFAULT_CROP;
static int  s_unlimit_saved = 1, s_unlimit = 1;
static int  s_order_saved = 1, s_order = 1;
static int  s_scale_saved = 4, s_scale = 4;
enum { FLASH_OFF, FLASH_GLOW, FLASH_SOFT, FLASH_NONE, FLASH_MODES };
static int  s_flash_saved = FLASH_GLOW, s_flash = FLASH_GLOW;

static FILE *s_scroll_log, *s_oam_log, *s_ppu_log;
static long  s_frame;

/* Line y continues the picture of line y - 1: background on for both, same
 * X, next row (a nametable's row 239 wraps to its own row 0). */
static bool continues(int y)
{
    if (!(cyc_render_line_mask(y) & 0x08) || !(cyc_render_line_mask(y - 1) & 0x08)) return false;
    if (cyc_render_line_scroll_x(y) != cyc_render_line_scroll_x(y - 1)) return false;
    int a = cyc_render_line_scroll_y(y - 1), b = cyc_render_line_scroll_y(y);
    if (b == (a + 1) % SCROLL_H) return true;
    return a % 240 == 239 && b == a - 239;
}

static int busiest_line(void)
{
    const uint8_t *oam = cyc_render_oam();
    int most = 0;
    for (int py = 0; py < NES_H; ++py) {
        int rows = cyc_render_line_sprite16(py) ? 16 : 8, n = 0;
        for (int slot = 0; slot < 64; ++slot) {
            int r = py - (oam[slot * 4] + 1);
            if (oam[slot * 4] < 0xEF && r >= 0 && r < rows) ++n;
        }
        if (n > most) most = n;
    }
    return most;
}



/* ---- flash limit (FlashLimit) ---- */
enum { FL_MAX_CHANGED = 5, FL_MAX_FRAMES = 150, FL_MIN_LIT = 3 };
static const double FL_GLOW_CAP = 0.45, FL_GLOW_RISE = 0.08, FL_GLOW_FALL = 0.04, FL_SOFT = 0.25;
static uint8_t  s_fl_prev[16];          /* last frame's background palette */
static uint8_t  s_fl_base[16];          /* the colours before the flash */
static uint8_t  s_fl_hot[16];           /* the flash's colours (kept while it fades) */
static bool     s_fl_hotv[16];          /* s_fl_hot[i] holds a flash colour */
static bool     s_fl_active, s_fl_have_prev;
static int      s_fl_frames;
static double   s_fl_level;             /* how much of the flash colour shows, 0-1 */
static uint32_t s_fl_from[16], s_fl_to[16];
static int      s_fl_map;               /* colours to swap in the background this frame */

/* NES colour brightness step: -1 for the blacks, else the row 0-3. */
static int nes_lum(uint8_t v) { v &= 0x3F; return (v & 15) >= 13 ? -1 : v >> 4; }
static bool fl_entry(int i) { return i == 0 || (i & 3); }   /* 4/8/12 are not drawn */

static uint32_t mixc(uint32_t a, uint32_t b, double t)
{
    uint32_t out = 0xFF000000u;
    for (int sh = 0; sh < 24; sh += 8) {
        double ca = (a >> sh) & 255, cb = (b >> sh) & 255;
        out |= (uint32_t)(ca + (cb - ca) * t + 0.5) << sh;
    }
    return out;
}

/* Once per frame (frame_end): follow the game's palette, decide whether a
 * flash is on, and build the colour swaps the picture uses. */
static void flash_frame(bool cinema)
{
    uint8_t cur[16];
    for (int i = 0; i < 16; ++i) cur[i] = cyc_render_palette(i) & 0x3F;
    if (!s_fl_have_prev || cinema || s_flash == FLASH_OFF) {
        s_fl_active = false;
        s_fl_level = 0;
    } else if (!s_fl_active) {
        int changed = 0, jumped = 0, lit = 0;
        for (int i = 0; i < 16; ++i) {
            if (!fl_entry(i)) continue;
            lit += nes_lum(s_fl_prev[i]) >= 0;
            if (cur[i] == s_fl_prev[i]) continue;
            ++changed;
            jumped += nes_lum(cur[i]) - nes_lum(s_fl_prev[i]) >= 2;
        }
        if (jumped && changed <= FL_MAX_CHANGED && lit >= FL_MIN_LIT) {
            s_fl_active = true;
            s_fl_frames = 0;
            memcpy(s_fl_base, s_fl_prev, sizeof(s_fl_base));
            if (s_flash == FLASH_GLOW && s_fl_level <= 0) s_fl_level = 0;
        }
    }
    if (s_fl_active) {
        bool back = true;
        for (int i = 0; i < 16; ++i) if (fl_entry(i) && cur[i] != s_fl_base[i] && nes_lum(cur[i]) > nes_lum(s_fl_base[i])) back = false;
        if (back || ++s_fl_frames > FL_MAX_FRAMES) {
            s_fl_active = false;
            if (!back) s_fl_level = 0;            /* lasted too long: not a flash, show it */
        } else {
            for (int i = 0; i < 16; ++i)
                if (fl_entry(i) && nes_lum(cur[i]) > nes_lum(s_fl_base[i])) { s_fl_hot[i] = cur[i]; s_fl_hotv[i] = true; }
        }
    }
    if (s_flash == FLASH_GLOW) {
        if (s_fl_active) { s_fl_level += FL_GLOW_RISE; if (s_fl_level > FL_GLOW_CAP) s_fl_level = FL_GLOW_CAP; }
        else             { s_fl_level -= FL_GLOW_FALL; if (s_fl_level < 0) s_fl_level = 0; }
    } else {
        s_fl_level = !s_fl_active ? 0 : s_flash == FLASH_SOFT ? FL_SOFT : 0;
    }

    /* The swaps: while a flash is on, every flashing colour shows as a mix of
     * its colour before the flash and the flash colour; while a glow fades
     * after it, the game's colours (back to the base) show the glow. A
     * colour two entries would swap differently is left alone. */
    s_fl_map = 0;
    bool fading = !s_fl_active && s_flash == FLASH_GLOW && s_fl_level > 0;
    if (s_fl_active || fading) {
        for (int i = 0; i < 16; ++i) {
            if (!fl_entry(i)) continue;
            /* only the colours the flash brightened; others (the sky's
             * colour cycling, the colours it darkens) stay as the game's */
            if (!s_fl_hotv[i]) continue;
            uint8_t hot = s_fl_hot[i];
            if (s_fl_active ? nes_lum(cur[i]) <= nes_lum(s_fl_base[i]) : cur[i] != s_fl_base[i]) continue;
            uint32_t from = cyc_render_color(i);
            uint32_t to = mixc(cyc_render_color_value(s_fl_base[i]), cyc_render_color_value(hot), s_fl_level);
            int k;
            for (k = 0; k < s_fl_map && s_fl_from[k] != from; ++k) {}
            if (k < s_fl_map) { if (s_fl_to[k] != to) s_fl_to[k] = from; continue; }   /* conflict: keep */
            s_fl_from[s_fl_map] = from;
            s_fl_to[s_fl_map++] = to;
        }
    }
    if (!s_fl_active && !fading) memset(s_fl_hotv, 0, sizeof(s_fl_hotv));
    memcpy(s_fl_prev, cur, sizeof(s_fl_prev));
    s_fl_have_prev = true;
}

static uint32_t fl_swap(uint32_t c)
{
    for (int k = 0; k < s_fl_map; ++k) if ((s_fl_from[k] & 0xFFFFFFu) == (c & 0xFFFFFFu)) return s_fl_to[k];
    return c;
}

/* ---- the redrawn picture ----
 * The machine's own picture, the background alone (the engine's capture,
 * with every mid-frame split and raster effect as the game drew it) and
 * every sprite from OAM on top, without the 8-per-line limit. */
static uint32_t s_native[NES_W * NES_H];
static uint32_t s_bg[NES_W * NES_H];
static uint8_t  s_bgop[NES_W * NES_H];
static uint8_t  s_at[NES_W * NES_H];      /* sprite pixel: 1 in front of the background, 2 behind */
static uint32_t s_spr[NES_W * NES_H];
static uint32_t s_comp[NES_W * NES_H];
static uint32_t s_big[NES_W * SCALE_MAX * NES_H * SCALE_MAX];
static int      s_slots[64], s_nslots;
static long     s_prepared = -1;
static bool     s_have_comp;

/* Lower on screen in front. The game rotates its sprite list every frame,
 * so ties are broken by X, tile and attributes, never by slot: the same
 * overlap draws the same way every frame. */
static bool in_front(const uint8_t *a, const uint8_t *b)
{
    if (a[0] != b[0]) return a[0] > b[0];
    if (a[3] != b[3]) return a[3] < b[3];
    if (a[1] != b[1]) return a[1] < b[1];
    return a[2] < b[2];
}

static void sprite_order(int order)
{
    const uint8_t *oam = cyc_render_oam();
    s_nslots = 0;
    for (int slot = 0; slot < 64; ++slot)
        if (oam[slot * 4] < 0xEF) s_slots[s_nslots++] = slot;
    if (order != 1) return;
    for (int i = 1; i < s_nslots; ++i) {
        int v = s_slots[i], j = i;
        while (j > 0 && in_front(oam + v * 4, oam + s_slots[j - 1] * 4)) { s_slots[j] = s_slots[j - 1]; --j; }
        s_slots[j] = v;
    }
}

static uint16_t sprite_pattern(const uint8_t *o, bool tall, uint16_t table, int row)
{
    return tall ? (uint16_t)(((o[1] & 1) ? 0x1000 : 0) + (o[1] & 0xFE) * 16 + (row >= 8 ? 16 : 0))
                : (uint16_t)(table + o[1] * 16);
}

/* Every sprite, no 8-per-line limit, in s_slots order: s_spr gets the top
 * opaque sprite pixel's colour, s_at 1 (in front) or 2 (behind the
 * background). Like the NES, the first opaque sprite takes the pixel even
 * when it is behind the background. */
static void sprite_layer(bool limit8)
{
    memset(s_at, 0, sizeof(s_at));
    const uint8_t *oam = cyc_render_oam();
    uint32_t col[16];
    for (int i = 0; i < 16; ++i) col[i] = cyc_render_color(16 + i);
    for (int py = 0; py < NES_H; ++py) {
        uint8_t mask = cyc_render_line_mask(py);
        if (!(mask & 0x10)) continue;
        bool tall = cyc_render_line_sprite16(py);
        int rows = tall ? 16 : 8;
        uint16_t table = cyc_render_line_sprite_table(py);
        uint8_t *at = s_at + py * NES_W;
        uint32_t *out = s_spr + py * NES_W;
        int found = 0;
        for (int k = 0; k < s_nslots; ++k) {
            const uint8_t *o = oam + s_slots[k] * 4;
            int r = py - (o[0] + 1);
            if (r < 0 || r >= rows) continue;
            if (limit8 && ++found > 8) break;
            unsigned attr = o[2];
            int row = (attr & 0x80) ? rows - 1 - r : r;
            uint16_t pattern = sprite_pattern(o, tall, table, row);
            uint8_t lo = cyc_render_chr((uint16_t)(pattern + (row & 7)));
            uint8_t hi = cyc_render_chr((uint16_t)(pattern + (row & 7) + 8));
            if (!(lo | hi)) continue;
            for (int c = 0; c < 8; ++c) {
                int px = o[3] + c;
                if (px >= NES_W) break;
                if (at[px] || (px < 8 && !(mask & 0x04))) continue;
                int bit = (attr & 0x40) ? c : 7 - c;
                int v = ((lo >> bit) & 1) | (((hi >> bit) & 1) << 1);
                if (!v) continue;
                at[px] = (attr & 0x20) ? 2 : 1;
                out[px] = col[(attr & 3) * 4 + v];
            }
        }
    }
}

/* Background + every sprite into s_comp, sprites in the given order
 * (0 the game's, 1 lower in front). False if the background capture is
 * not ready yet (the first frame, or right after loading a state). */
static bool compose(int order, bool limit8, bool swap)
{
    if (!cyc_render_background(s_bg)) return false;
    memcpy(s_bgop, cyc_frame_bg_opaque(), sizeof(s_bgop));
    sprite_order(order);
    sprite_layer(limit8);
    swap = swap && s_fl_map > 0;
    for (int i = 0; i < NES_W * NES_H; ++i) {
        if (s_at[i] == 1 || (s_at[i] == 2 && !s_bgop[i])) s_comp[i] = s_spr[i];
        else s_comp[i] = swap ? fl_swap(s_bg[i]) : s_bg[i];
    }
    return true;
}

static bool grab_native(void)
{
    int w, h;
    const uint32_t *live = cyc_render_present(&w, &h);
    if (!live || w != NES_W || h != NES_H) return false;
    memcpy(s_native, live, sizeof(s_native));
    return true;
}

/* Scroll bands on the screen (see --scroll-log). Gameplay has 1-5 (HUD,
 * playfield, the train's layers); cinema scenes use a line-by-line wave or
 * letterbox effect with dozens, and change their sprites mid-frame, so the
 * redraw leaves them exactly as the NES drew them. */
enum { CINEMA_BANDS = 9 };
static int count_bands(void)
{
    int bands = 0;
    for (int y = 0; y < NES_H; ++y) {
        bool on = cyc_render_line_mask(y) & 0x08;
        if (y == 0 || (on ? !continues(y) : (cyc_render_line_mask(y - 1) & 0x08) != 0)) ++bands;
    }
    return bands;
}

static void prepare(void)
{
    s_prepared = s_frame;
    s_have_comp = false;
    if (!grab_native()) return;
    if (count_bands() >= CINEMA_BANDS) return;              /* cinema: as the NES drew it */
    if (s_unlimit) s_have_comp = compose(s_order, false, true);
    else if (s_fl_map) s_have_comp = compose(0, true, true);  /* the NES's own sprites, flash limited */
}

static int s_plain;   /* --plain 1: the engine's own picture, as before step 1 */

static const uint32_t *present(void *ctx, int *width, int *height)
{
    (void)ctx;
    if (s_plain) return NULL;
    if (s_prepared != s_frame) prepare();
    if (s_prepared != s_frame) return NULL;
    const uint32_t *src = s_have_comp ? s_comp : s_native;
    int k = s_scale;
    Crop c = s_crop;
    int ow = (NES_W - c.left - c.right) * k, oh = (NES_H - c.top - c.bottom) * k;
    if (ow <= 0 || oh <= 0) return NULL;
    for (int y = 0; y < oh; ++y) {
        const uint32_t *row = src + (c.top + y / k) * NES_W + c.left;
        uint32_t *out = s_big + (size_t)y * (size_t)ow;
        for (int x = 0; x < ow; ++x) out[x] = row[x / k];
    }
    *width = ow;
    *height = oh;
    return s_big;
}

/* The redrawn picture in the game's own order must equal the NES's picture
 * on every line with 8 sprites or fewer. Returns the mismatched pixels;
 * *lines gets the number of lines compared. */
static int sprite_check(int *lines)
{
    *lines = 0;
    if (!grab_native() || !compose(0, false, false)) return -1;
    const uint8_t *oam = cyc_render_oam();
    int bad = 0;
    for (int py = 0; py < NES_H; ++py) {
        int rows = cyc_render_line_sprite16(py) ? 16 : 8, n = 0;
        for (int slot = 0; slot < 64; ++slot) {
            int r = py - (oam[slot * 4] + 1);
            if (oam[slot * 4] < 0xEF && r >= 0 && r < rows) ++n;
        }
        if (n > 8) continue;
        ++*lines;
        for (int x = 0; x < NES_W; ++x)
            bad += (s_comp[py * NES_W + x] & 0xFFFFFFu) != (s_native[py * NES_W + x] & 0xFFFFFFu);
    }
    s_prepared = -1;   /* s_comp now holds the check's picture */
    return bad;
}

static void write_scroll(long f)
{
    int bands = 0;
    char buf[MAX_BANDS * 20 + 16];
    size_t len = 0;
    buf[0] = 0;
    for (int y = 0; y < NES_H; ++y) {
        bool on = cyc_render_line_mask(y) & 0x08;
        bool start;
        if (y == 0) start = true;
        else if (on) start = !continues(y);
        else start = (cyc_render_line_mask(y - 1) & 0x08) != 0;   /* off after on */
        if (!start) continue;
        if (bands++ >= MAX_BANDS) continue;
        if (on)
            len += (size_t)snprintf(buf + len, sizeof buf - len, " %d:%d,%d", y,
                                    cyc_render_line_scroll_x(y), cyc_render_line_scroll_y(y));
        else
            len += (size_t)snprintf(buf + len, sizeof buf - len, " %d:off", y);
    }
    const uint8_t *oam = cyc_render_oam();
    int n = 0;
    for (int i = 0; i < 64; ++i) n += oam[i * 4] < 0xEF;
    int lines, bad = sprite_check(&lines);
    fprintf(s_scroll_log, "%6ld  %2d  %2d  %2d %s  check %d/%d  flash %d %d\n", f, n, busiest_line(), bands, buf, bad, lines,
            s_fl_active, (int)(s_fl_level * 100 + 0.5));
}

static void write_ppu(long f)
{
    fprintf(s_ppu_log, "%ld pal ", f);
    for (int i = 0; i < 32; ++i) fprintf(s_ppu_log, "%02x", cyc_render_palette(i));
    fprintf(s_ppu_log, " chr");
    for (int k = 0; k < 8; ++k) {
        uint32_t h = 2166136261u;                       /* FNV-1a */
        for (int i = 0; i < 1024; ++i) h = (h ^ cyc_render_chr((uint16_t)(k * 1024 + i))) * 16777619u;
        fprintf(s_ppu_log, " %08x", (unsigned)h);
    }
    fprintf(s_ppu_log, " lines");
    for (int y = 0; y < NES_H; ++y) {
        uint16_t bg = cyc_render_line_bg_table(y), sp = cyc_render_line_sprite_table(y);
        bool tall = cyc_render_line_sprite16(y);
        uint8_t m = cyc_render_line_mask(y);
        if (y > 0 && bg == cyc_render_line_bg_table(y - 1) && sp == cyc_render_line_sprite_table(y - 1)
            && tall == cyc_render_line_sprite16(y - 1) && m == cyc_render_line_mask(y - 1))
            continue;
        fprintf(s_ppu_log, " %d:%c%c%c%02x", y, bg ? 'B' : 'b', sp ? 'S' : 's', tall ? 'T' : 't', m);
    }
    fputc('\n', s_ppu_log);
}

static bool parse_crop(const char *v, Crop *out)
{
    int t, b, l, r;
    char tail;
    if (!v || sscanf(v, "%d,%d,%d,%d%c", &t, &b, &l, &r, &tail) != 4) return false;
    if (t < 0 || b < 0 || l < 0 || r < 0 || t > CROP_MAX || b > CROP_MAX || l > CROP_MAX || r > CROP_MAX)
        return false;
    out->top = t; out->bottom = b; out->left = l; out->right = r;
    return true;
}

static void load_setting(void *ctx, const char *key, const char *value)
{
    (void)ctx;
    int v = atoi(value);
    if      (!strcmp(key, "OverscanTop"))    s_crop_saved.top = clampi(v, 0, CROP_MAX);
    else if (!strcmp(key, "OverscanBottom")) s_crop_saved.bottom = clampi(v, 0, CROP_MAX);
    else if (!strcmp(key, "OverscanLeft"))   s_crop_saved.left = clampi(v, 0, CROP_MAX);
    else if (!strcmp(key, "OverscanRight"))  s_crop_saved.right = clampi(v, 0, CROP_MAX);
    else if (!strcmp(key, "NoSpriteLimit"))  s_unlimit = s_unlimit_saved = v != 0;
    else if (!strcmp(key, "SpriteOrder"))    s_order = s_order_saved = clampi(v, 0, 1);
    else if (!strcmp(key, "PresentScale"))   s_scale = s_scale_saved = clampi(v, 1, SCALE_MAX);
    else if (!strcmp(key, "FlashLimit"))     s_flash = s_flash_saved = clampi(v, 0, FLASH_MODES - 1);
    s_crop = s_crop_saved;
}

static void save_settings(void *ctx, FILE *f)
{
    (void)ctx;
    fprintf(f, "OverscanTop = %d\n", s_crop_saved.top);
    fprintf(f, "OverscanBottom = %d\n", s_crop_saved.bottom);
    fprintf(f, "OverscanLeft = %d\n", s_crop_saved.left);
    fprintf(f, "OverscanRight = %d\n", s_crop_saved.right);
    fprintf(f, "NoSpriteLimit = %d\n", s_unlimit_saved);
    fprintf(f, "SpriteOrder = %d\n", s_order_saved);
    fprintf(f, "PresentScale = %d\n", s_scale_saved);
    fprintf(f, "FlashLimit = %d\n", s_flash_saved);
}

static void power_on(void *ctx)
{
    (void)ctx;
    s_frame = 0;
    s_prepared = -1;
    s_fl_have_prev = s_fl_active = false;
    s_fl_level = 0;
    if (s_scroll_log) { fprintf(s_scroll_log, "# power on\n"); fflush(s_scroll_log); }
}

static void state_loaded(void *ctx)
{
    (void)ctx;
    s_prepared = -1;
    s_fl_have_prev = s_fl_active = false;
    s_fl_level = 0;
    if (s_scroll_log) { fprintf(s_scroll_log, "# state loaded at frame %ld\n", s_frame); fflush(s_scroll_log); }
}

static void frame_end(void *ctx)
{
    (void)ctx;
    long f = s_frame++;
    static bool capture_on;
    if (!capture_on) {
        cyc_render_capture_background(true);   /* whole from the next frame */
        capture_on = true;
    }
    flash_frame(count_bands() >= CINEMA_BANDS);
    if (s_scroll_log) { write_scroll(f); fflush(s_scroll_log); }
    if (s_ppu_log) write_ppu(f);
    if (s_oam_log) {
        const uint8_t *oam = cyc_render_oam();
        fprintf(s_oam_log, "%ld", f);
        for (int i = 0; i < 64; ++i)
            fprintf(s_oam_log, " %02x%02x%02x%02x", oam[i * 4], oam[i * 4 + 1], oam[i * 4 + 2], oam[i * 4 + 3]);
        fputc('\n', s_oam_log);
    }
}

/* ---- options ---- */
static const CycHostOption s_options[] = {
    { "--scroll-log", true, "FILE: the screen's scroll bands and sprite counts every frame" },
    { "--oam-log",    true, "FILE: the frame's 64 sprite entries (Y tile attr X, hex) every frame" },
    { "--ppu-log",    true, "FILE: palette, CHR window checksums and per-line PPU changes every frame" },
    { "--overscan",        true, "T,B,L,R: crop this many pixels for this run" },
    { "--no-sprite-limit", true, "0|1: draw every sprite (no flicker) for this run" },
    { "--sprite-order",    true, "0|1: overlaps in the game's order / lower on screen in front" },
    { "--present-scale",   true, "K: picture scale 1-6 (default 4)" },
    { "--flash-limit",     true, "0-3: lightning flashes as the game / gentle glow / soft / none" },
    { "--plain",           true, "0|1: 1 shows the engine's own picture (no crop, no redraw), for comparing" },
};

static bool parse_int(const char *value, int lo, int hi, int *out)
{
    char *end;
    long v = strtol(value, &end, 10);
    if (!*value || *end || v < lo || v > hi) return false;
    *out = (int)v;
    return true;
}

static bool option(void *ctx, const char *name, const char *value)
{
    (void)ctx;
    if (!strcmp(name, "--overscan"))        return parse_crop(value, &s_crop);
    if (!strcmp(name, "--no-sprite-limit")) return parse_int(value, 0, 1, &s_unlimit);
    if (!strcmp(name, "--sprite-order"))    return parse_int(value, 0, 1, &s_order);
    if (!strcmp(name, "--flash-limit"))     return parse_int(value, 0, FLASH_MODES - 1, &s_flash);
    if (!strcmp(name, "--plain"))           return parse_int(value, 0, 1, &s_plain);
    if (!strcmp(name, "--present-scale"))   return parse_int(value, 1, SCALE_MAX, &s_scale);
    FILE **fp = !strcmp(name, "--scroll-log") ? &s_scroll_log
              : !strcmp(name, "--oam-log")    ? &s_oam_log
              : !strcmp(name, "--ppu-log")    ? &s_ppu_log : NULL;
    if (!fp) return false;
    if (*fp) fclose(*fp);
    *fp = fopen(value, "w");
    if (!*fp) { perror(value); return false; }
    if (fp == &s_scroll_log)
        fprintf(*fp, "# frame  sprites  busiestLine  bands  line:scrollX,scrollY ... (line:off = background off)\n");
    else if (fp == &s_ppu_log)
        fprintf(*fp, "# frame pal <32 bytes> chr <8 x 1KB checksums> lines <y:[Bb][Ss][Tt]mask> (B/S = $1000 table, T = 8x16)\n");
    return true;
}

/* ---- the in-game menu (recomp-ui runtime menu) ----
 * A change applies at once and is saved to config.ini [Game]. */
#ifdef CYC_WITH_RECOMP_UI
#include "recomp_runtime_ui.h"

static const char *const ORDER_CHOICES[] = { "Game's order", "Lower on screen in front" };
static const char *const CROP_CHOICES[] = { "Off", "Standard", "More", "Custom (config.ini)" };
static const char *const FLASH_CHOICES[] = { "Off (as the game)", "Gentle glow", "Soft", "None" };
static const Crop CROP_PRESETS[] = { { 0, 0, 0, 0 }, { 8, 8, 8, 8 }, { 12, 12, 12, 12 } };

static const RecompRuntimeUiItem s_menu[] = {
    { "ng2.flash", "Picture", "Lightning flashes",
      "Lightning makes the whole background flash white in fast bursts. Gentle glow: it brightens and "
      "fades softly instead. Soft: a faint flash. None: no flash. Off: exactly as the game.",
      RECOMP_RUNTIME_UI_CHOICE, 0, 3, 1, FLASH_CHOICES, 4, NULL },
    { "ng2.unlimit", "Picture", "No sprite flicker",
      "Draws every sprite every frame instead of the NES's 8 per line, so enemies, Ryu and his "
      "shadow clones stop flickering.",
      RECOMP_RUNTIME_UI_BOOL, 0, 1, 1, NULL, 0, NULL },
    { "ng2.order", "Picture", "Overlapping sprites",
      "Which sprite is in front where two overlap (with No sprite flicker on).",
      RECOMP_RUNTIME_UI_CHOICE, 0, 1, 1, ORDER_CHOICES, 2, NULL },
    { "ng2.crop", "Picture", "Edge crop",
      "Hides the screen edges where the NES draws scrolling garbage. Standard: 8 pixels.",
      RECOMP_RUNTIME_UI_CHOICE, 0, 3, 1, CROP_CHOICES, 4, NULL },
};

static bool key_is(const RecompRuntimeUiItem *it, const char *k) { return it->key && !strcmp(it->key, k); }

static int crop_preset(void)
{
    for (int i = 0; i < 3; ++i) {
        const Crop *c = &CROP_PRESETS[i];
        if (s_crop.top == c->top && s_crop.bottom == c->bottom && s_crop.left == c->left && s_crop.right == c->right)
            return i;
    }
    return 3;
}

static int menu_get(void *ctx, const RecompRuntimeUiItem *it, int *out)
{
    (void)ctx;
    if (key_is(it, "ng2.unlimit")) *out = s_unlimit;
    else if (key_is(it, "ng2.order")) *out = s_order;
    else if (key_is(it, "ng2.crop")) *out = crop_preset();
    else if (key_is(it, "ng2.flash")) *out = s_flash;
    else return 0;
    return 1;
}

static int menu_set(void *ctx, const RecompRuntimeUiItem *it, int v)
{
    (void)ctx;
    if (key_is(it, "ng2.unlimit")) { s_unlimit = s_unlimit_saved = v != 0; s_prepared = -1; }
    else if (key_is(it, "ng2.order")) { s_order = s_order_saved = clampi(v, 0, 1); s_prepared = -1; }
    else if (key_is(it, "ng2.flash")) { s_flash = s_flash_saved = clampi(v, 0, FLASH_MODES - 1); s_prepared = -1; }
    else if (key_is(it, "ng2.crop")) {
        if (v < 0 || v > 2) return 0;              /* Custom: edit config.ini */
        s_crop = s_crop_saved = CROP_PRESETS[v];
    }
    else return 0;
    return 1;
}

static int menu_enabled(void *ctx, const RecompRuntimeUiItem *it)
{
    (void)ctx;
    if (key_is(it, "ng2.order")) return s_unlimit;
    return 1;
}

static const RecompRuntimeUiCallbacks s_menu_callbacks = {
    .get_value = menu_get, .set_value = menu_set, .is_enabled = menu_enabled,
};
#define NG2_MENU_ITEMS     s_menu
#define NG2_MENU_COUNT     (sizeof(s_menu) / sizeof(s_menu[0]))
#define NG2_MENU_CALLBACKS (&s_menu_callbacks)
#else
#define NG2_MENU_ITEMS     NULL
#define NG2_MENU_COUNT     0
#define NG2_MENU_CALLBACKS NULL
#endif

static CycHostExtras s_extras = {
    .present         = present,
    .load_setting    = load_setting,
    .save_settings   = save_settings,
    .power_on        = power_on,
    .frame_end       = frame_end,
    .options         = s_options,
    .option_count    = sizeof(s_options) / sizeof(s_options[0]),
    .option          = option,
    .state_loaded    = state_loaded,
    .menu_items      = NG2_MENU_ITEMS,
    .menu_item_count = NG2_MENU_COUNT,
    .menu_callbacks  = NG2_MENU_CALLBACKS,
};

const CycHostExtras *cyc_host_extras(void) { return &s_extras; }
