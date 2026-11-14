/*
 * ng2_extras.c - Ninja Gaiden II's additions to the NESRecomp cycle host
 * (cyc_host_extras.h).
 *
 * Milestone 1: measurement only. Nothing here changes what the emulated
 * machine does or what the window shows (present is left to the engine), so
 * this build plays exactly like the original. The features (crop, no
 * flicker, flash limiter, smooth motion) come later, one at a time.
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
};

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
    fprintf(s_scroll_log, "%6ld  %2d  %2d  %2d %s\n", f, n, busiest_line(), bands, buf);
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

static void power_on(void *ctx)
{
    (void)ctx;
    s_frame = 0;
    if (s_scroll_log) { fprintf(s_scroll_log, "# power on\n"); fflush(s_scroll_log); }
}

static void state_loaded(void *ctx)
{
    (void)ctx;
    if (s_scroll_log) { fprintf(s_scroll_log, "# state loaded at frame %ld\n", s_frame); fflush(s_scroll_log); }
}

static void frame_end(void *ctx)
{
    (void)ctx;
    long f = s_frame++;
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
};

static bool option(void *ctx, const char *name, const char *value)
{
    (void)ctx;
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

static CycHostExtras s_extras = {
    .power_on     = power_on,
    .frame_end    = frame_end,
    .options      = s_options,
    .option_count = sizeof(s_options) / sizeof(s_options[0]),
    .option       = option,
    .state_loaded = state_loaded,
};

const CycHostExtras *cyc_host_extras(void) { return &s_extras; }
