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
 *   Smooth motion [Game] PresentRate (0 = 60, or 120/180/240): extra
 *                 pictures between the NES's frames. Every scroll band (the
 *                 HUD, the playfield, each layer of the train) glides on its
 *                 own from its previous position to its current one (drawn
 *                 up to 1/60 s behind the game, like DD2 and Blades of
 *                 Steel). Steps above 8 px (a jump or a new screen) are not
 *                 glided; cinema scenes never are. The gap a band leaves at
 *                 its edge (at most 8 px) is under the edge crop.
 *                 [Game] CharGlide (default 1): characters glide too. Each
 *                 frame every sprite is matched to the same tile in the
 *                 previous frame, touching sprites are grouped into
 *                 characters, and a character glides only when 70% of its
 *                 matched pieces agree on one movement. Unsure ones stay
 *                 where the game put them on screen. 0: every sprite stays
 *                 where the game put it on screen.
 *                 Vertical scrolling is not glided yet.
 *                 [Game] EmuThread (default 1): with PresentRate above 60,
 *                 the next NES frame runs on a second core while the
 *                 in-between pictures are shown (the engine's
 *                 present_from_snapshot, as Blades of Steel). Without it
 *                 (DD2 v1's way) the pacing log showed NG2's frames take
 *                 6.7 ms (median) to 10-12 ms, the pictures can only come
 *                 after that, and about a third of them were dropped:
 *                 180 gave ~110 pictures a second, unevenly spaced. With it,
 *                 in-between pictures read only what prepare() copied.
 *
 *   Screen shake  [Game] ScreenShake: 0 (default) holds the scenery still
 *                 when the game shakes it (the Act 1 boss: the playfield
 *                 jumps 4 px every other frame for ~1 s; sprites are not
 *                 shaken), 1 as the game. Sideways shakes only. The first
 *                 shaken frame shows (it is only known as a shake when the
 *                 next frame undoes it).
 *
 *   Mouse         [Game] HideMouse (default 1): the mouse pointer hides
 *                 after 2 s still over the window, back when moved.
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
#include <math.h>
#ifdef CYC_WITH_SDL
#include <SDL.h>
#endif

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
static int  s_rate_saved, s_present_rate;          /* 0: 60 pictures a second */
/* A FRESH config (no PresentRate yet, e.g. a new AppImage folder) starts at
 * 240 pictures with VSync and the linear filter off. The engine's fresh
 * defaults (60 pictures, VSync on) left still softening off, and 240 with
 * VSync still on crawls (NG1, Dec 12). The engine applies VSync every frame
 * from its settings, so setting it at power-on works. */
static bool s_rate_in_config;
#if defined(__GNUC__)
/* the window's settings (cyc_sdl.c); absent in builds without a window */
extern void cyc_host_display_set(int vsync, int integer_scale, int linear_filter) __attribute__((weak));
#define NG2_HAVE_DISPLAY_SET (cyc_host_display_set != NULL)
#else
#define NG2_HAVE_DISPLAY_SET 0
static void cyc_host_display_set(int vsync, int integer_scale, int linear_filter) { (void)vsync; (void)integer_scale; (void)linear_filter; }
#endif
static int  s_glide_saved = 1, s_glide = 1;
static int  s_thread_saved = 1, s_thread = 1;
/* CameraEasing (menu Smooth motion -> Camera easing): 0 Quick, 1 Gentle,
 * 2 Softest (default). See ease_band(). */
static int  s_ease_saved = 2, s_ease = 2;
static int  s_shake_saved = 0, s_shake = 0;       /* ScreenShake: 1 as the game, 0 (default) steady */     /* EmuThread: next frame on a 2nd core during in-between pictures */
static CycHostExtras s_extras;                     /* defined at the end */
static int    s_soft_saved = 40, s_soft = 40;    /* StillSoften: % when still, 0 off; default 40 (Medium, as NG1) */
static double s_soft_prev, s_soft_cur;           /* last frame's soften value, this frame's (0..1) */
static int    s_soft_top_line;                   /* playfield's first NES line (the HUD above stays sharp) */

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
static void sprite_layer(void)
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
        for (int k = 0; k < s_nslots; ++k) {
            const uint8_t *o = oam + s_slots[k] * 4;
            int r = py - (o[0] + 1);
            if (r < 0 || r >= rows) continue;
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
static bool compose(int order)
{
    if (!cyc_render_background(s_bg)) return false;
    memcpy(s_bgop, cyc_frame_bg_opaque(), sizeof(s_bgop));
    sprite_order(order);
    sprite_layer();
    for (int i = 0; i < NES_W * NES_H; ++i)
        s_comp[i] = (s_at[i] == 1 || (s_at[i] == 2 && !s_bgop[i])) ? s_spr[i] : s_bg[i];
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


/* ---- smooth motion: scroll bands and character glide ---- */
enum { MAX_PF_BANDS = 8, SMOOTH_MAX_STEP = 8, GL_REACH = 10, GL_AGREE = 70, SPLIT_HOLD = 30, GL_MIN_PIXELS = 20 };
/* A band, and its screen-shake state: the Act 1 boss shakes the playfield
 * (not the sprites) 4 px sideways every other frame for about a second
 * (0,4,0,4... below the HUD). A step that undoes the previous one (2-8 px)
 * starts a shake; while the band only flips between its steady X (sx) and
 * the shaken one, sx stays. ScreenShake 0 draws the band at sx. */
typedef struct { int start, x; bool on; int sx, other, lastd, quiet; bool shaking; } Band;
static Band   s_band[MAX_PF_BANDS], s_band_prev[MAX_PF_BANDS];
static int    s_nband, s_nband_prev;           /* 0: nothing to glide (cinema, or the first frame) */
static int    s_band_dx[MAX_PF_BANDS];
/* Each band's eased motion. The game's camera steps 1,2,1,2 px (1.5 px a
 * frame), the train's sky 1,0,1,0: drawn as is, the speed changes 30 times
 * a second, which fine patterns (the fences) show as shimmer.
 * CameraEasing (ported from Ninja Gaiden 1, Dec 13):
 *   0 Quick - the average of the last 4 steps, pulled gently (15% a frame)
 *     toward one step behind (NG2's easing before Dec 13; characters always
 *     use it, so Ryu and the enemies are drawn where they are);
 *   1 Gentle / 2 Softest (default) - the scenery follows the moving average
 *     of the game's last 6 / 8 positions: a start ramps up over 6 / 8 frames
 *     (Softest: 0.12, 0.38, 0.5 ... 1.5 px a frame), a stop ramps down the
 *     same way, a run is exactly 1.5 px a frame. Ninja Gaiden's camera goes
 *     from rest to full speed in one frame; on an LED at 240 pictures the
 *     fences showed that as a flash at every start and stop.
 * Never past the game's position, and never more than 8 px behind (the edge
 * crop) at ANY picture of the frame: the frame's own picture (phase 0) comes
 * after the game's next step, so the picture may trail at most 8 px minus
 * that step at the frame's end (room = 8 - the larger of the last 2 steps).
 * NG1's Softest+ (10 frames) trails 6.75 + 2 = 8.75 px at phase 0 on the
 * 1,2 rhythm: clamped there, every other frame one picture stood still and
 * the next jumped 3.5 px (4x). And a fast layer (the train's ground, 7 px a
 * frame) would have hopped 7 px once a frame. Simulated on the recorded
 * play (tools/ease_sim.py, tools/ease_rule.py): with the room rule Softest, the
 * train's 0.5 / 2 / 7 px layers and starts/stops are all evenly spaced; a
 * 10-frame window cannot fit (bump at the start, cut-off stop): not offered. */
enum { EASE_N = 4, EASE_MAX = 8 };
/* hist: the last EASE_MAX steps, newest last. run: the last steady run's speed. */
typedef struct { double x, d0, v; double hist[EASE_MAX]; bool valid; double run; } BandMotion;
/* bands_frame() sets s_ease_on to CameraEasing while it eases the bands;
 * 0 (Quick) everywhere else (characters). */
static int s_ease_on;
static int ease_window(void) { return s_ease_on == 2 ? 8 : s_ease_on == 1 ? 6 : EASE_N; }
static BandMotion s_bm[MAX_PF_BANDS], s_bm_prev[MAX_PF_BANDS];
static const double EASE_GAIN = 0.15;

static void ease_band(BandMotion *m, double d, bool jump)
{
    if (jump || !m->valid) {
        m->x = 0;
        /* new: where the last picture was (the game's previous position).
         * (NG1: -d put it two steps behind; a band starting from rest with no
         * history jerked back 2 px before moving: the fence flashed.) */
        m->d0 = 0;
        double sp = s_ease_on ? fabs(d) : fabs(d) <= 2 ? 1.5 : fabs(d);  /* at running speed (see below) */
        for (int i = 0; i < EASE_MAX; ++i) m->hist[i] = jump || d == 0 ? 0 : d > 0 ? sp : -sp;
        /* Gentle/Softest: as if it had moved at this speed for the whole
         * window, so the picture already trails by the moving average's lag. */
        if (s_ease_on && !jump) m->d0 = -d * (ease_window() - 1) / 2.0;
        m->valid = true;
        if (jump) { m->v = 0; return; }
    } else {
        m->d0 += m->v;                             /* where last frame's pictures ended */
        /* Quick, starting from rest: Ryu and the camera go from 0 to full
         * speed at once; averaged with the zeros before it the picture crept
         * off, fell behind and wobbled catching up. A start begins at the
         * last run's speed (1.5 the first time). */
        bool rest = m->hist[EASE_MAX - 1] == 0 && fabs(m->x - m->d0) < 0.01;
        if (!s_ease_on && rest && d != 0) {
            double sp = m->run > 0 ? m->run : (fabs(d) <= 2 ? 1.5 : fabs(d));
            for (int i = 0; i < EASE_MAX; ++i) m->hist[i] = d > 0 ? sp : -sp;
        }
    }
    m->x += d;
    for (int i = 0; i < EASE_MAX - 1; ++i) m->hist[i] = m->hist[i + 1];
    m->hist[EASE_MAX - 1] = d;
    int win = ease_window();
    double avg = 0;
    for (int i = EASE_MAX - win; i < EASE_MAX; ++i) avg += m->hist[i];
    avg /= win;
    {   /* remember a steady run's speed (the last 4 steps one way) */
        bool same = true;
        for (int i = EASE_MAX - EASE_N; i < EASE_MAX; ++i)
            same = same && m->hist[i] != 0 && (m->hist[i] > 0) == (m->hist[EASE_MAX - 1] > 0);
        if (same && !jump) {
            double a4 = 0;
            for (int i = EASE_MAX - EASE_N; i < EASE_MAX; ++i) a4 += m->hist[i];
            m->run = fabs(a4 / EASE_N);
        }
    }
    double e = m->x - m->d0;                       /* how far the picture is behind the game */
    double v = s_ease_on ? avg : avg + EASE_GAIN * (e - avg);
    if (e >= 0) v = v < 0 ? 0 : v > e ? e : v;    /* never past the game's position */
    else        v = v > 0 ? 0 : v < e ? e : v;
    /* never more than 8 px behind at the next frame's first picture either */
    double room = SMOOTH_MAX_STEP - fmax(fabs(m->hist[EASE_MAX - 1]), fabs(m->hist[EASE_MAX - 2]));
    if (room < 0) room = 0;
    if (e - v > room) v = e - room;
    if (e - v < -room) v = e + room;
    m->v = v;
}

/* How far band b's picture is shifted (native px, + = drawn further right)
 * at this picture's phase. */
static double band_offset(int b, double phase)
{
    if (b < 0) return 0;
    const BandMotion *m = &s_bm[b];
    if (!m->valid) return 0;
    double off = m->x - (m->d0 + m->v * phase);
    return off > SMOOTH_MAX_STEP ? SMOOTH_MAX_STEP : off < -SMOOTH_MAX_STEP ? -SMOOTH_MAX_STEP : off;
}
static int s_cam_band = -1;
static int step_x(int d);
/* ScreenShake 0: how far band b is shaken off its steady position. */
static int shake_off(int b)
{
    if (s_shake || b < 0 || !s_band[b].on) return 0;
    return step_x(s_band[b].x - s_band[b].sx);
}
static bool shake_active(void)
{
    for (int b = 0; b < s_nband; ++b) if (shake_off(b)) return true;
    return false;
}
static int8_t s_line_band[NES_H];               /* band of each line, -1 none */
static int    s_cam_dx;                         /* the playfield's (largest band's) step */
static double s_phase;                          /* how far into the frame this picture is, 0-1 */

static int wrap_step(int d, int span) { d %= span; if (d < 0) d += span; return d >= span / 2 ? d - span : d; }
static int step_x(int d)   /* across 512, or 256 for a band that wraps there: the shorter */
{
    int a = wrap_step(d, 512), b = wrap_step(d, 256);
    return abs(b) < abs(a) ? b : a;
}

/* Screen shake, per screen line (a band can exist only while shaken: the
 * boss's playfield lines up with the HUD at rest, so its split appears only
 * on the shaken frames). Each line's X is followed every frame; a step that
 * undoes the previous one (2-8 px) starts a shake, and the line's steady X
 * stays where the line returned to while it only flips between the two. */
static int     s_line_px[NES_H], s_line_d[NES_H], s_line_sx[NES_H], s_line_sx_prev[NES_H];
static int     s_line_other[NES_H], s_line_quiet[NES_H];
static bool    s_line_shaking[NES_H], s_line_entering[NES_H], s_line_have;

static void shake_lines(void)
{
    for (int y = 0; y < NES_H; ++y) {
        int x = cyc_render_line_scroll_x(y);
        s_line_sx_prev[y] = s_line_sx[y];
        s_line_entering[y] = false;
        if (!s_line_have) { s_line_px[y] = s_line_sx[y] = s_line_sx_prev[y] = x; s_line_d[y] = 0; s_line_shaking[y] = false; continue; }
        int rd = step_x(x - s_line_px[y]);
        if (s_line_shaking[y]) {
            if (x == s_line_other[y]) s_line_quiet[y] = 0;
            else if (x == s_line_sx[y]) { if (++s_line_quiet[y] > 60) s_line_shaking[y] = false; }
            else { s_line_shaking[y] = false; s_line_sx[y] = x; }
        } else if (s_line_d[y] && rd == -s_line_d[y] && abs(rd) >= 2 && abs(rd) <= SMOOTH_MAX_STEP) {
            s_line_shaking[y] = s_line_entering[y] = true;
            s_line_other[y] = s_line_px[y];
            s_line_sx[y] = x;                      /* where it came back to */
            s_line_quiet[y] = 0;
        } else {
            s_line_sx[y] = x;
        }
        s_line_d[y] = rd;
        s_line_px[y] = x;
    }
    s_line_have = true;
}

/* Ninja Gaiden II's HUD always ends at line 48. At the stage's left edge
 * (X 0, Act 1-1's start, respawns) the playfield continues the HUD exactly
 * (HUD Y 432-479, playfield from Y 0) and the split vanishes for as long as
 * the camera rests there; kept for good once seen, so the camera's easing is
 * already running when it starts to move (NG1: line 56). */
enum { HUD_SPLIT_LINE = 48 };
static bool s_hud_split_seen;
static void bands_frame_eased(void);

static void bands_frame(void)
{
    s_ease_on = s_ease;
    bands_frame_eased();
    s_ease_on = 0;
}

static void bands_frame_eased(void)
{
    shake_lines();
    memcpy(s_band_prev, s_band, sizeof(s_band));
    memcpy(s_bm_prev, s_bm, sizeof(s_bm));
    memset(s_bm, 0, sizeof(s_bm));
    s_cam_band = -1;
    s_nband_prev = s_nband;
    s_nband = 0;
    s_cam_dx = 0;
    memset(s_line_band, -1, sizeof(s_line_band));
    /* A split the game really makes (the HUD at line 48, the train's
     * layers) can look continuous for a frame when both sides happen to
     * have the same scroll (the camera passing X 0 lines the playfield up
     * with the HUD: every 512 px of running, 237 times in the recorded
     * play). Merged, the playfield's smoothing restarted: a jump. So a
     * split seen in the last SPLIT_HOLD frames is kept. */
    static uint8_t split_age[NES_H];
    static bool split_init;
    if (!split_init) { memset(split_age, 255, sizeof(split_age)); split_init = true; }
    int starts[NES_H], n = 0;
    for (int y = 0; y < NES_H; ++y) {
        bool on = cyc_render_line_mask(y) & 0x08;
        bool real = y == 0 || (on ? !continues(y) : (cyc_render_line_mask(y - 1) & 0x08) != 0);
        if (real) split_age[y] = 0;
        else if (split_age[y] < 255) ++split_age[y];
        if (real && y == HUD_SPLIT_LINE) s_hud_split_seen = true;
        if (real || (on && (split_age[y] <= SPLIT_HOLD || (y == HUD_SPLIT_LINE && s_hud_split_seen))))
            starts[n++] = y;
    }
    if (n > MAX_PF_BANDS || n >= CINEMA_BANDS) return;
    int biggest = -1, most = 0;
    for (int b = 0; b < n; ++b) {
        int y0 = starts[b], y1 = b + 1 < n ? starts[b + 1] : NES_H;
        bool on = cyc_render_line_mask(y0) & 0x08;
        int x = on ? cyc_render_line_scroll_x(y0) : 0;
        s_band[b] = (Band){ y0, x, on, s_line_sx[y0], 0, 0, 0, s_line_entering[y0] };
        s_band_dx[b] = 0;
        for (int j = 0; j < s_nband_prev && on; ++j)
            if (s_band_prev[j].on && s_band_prev[j].start == y0) {
                /* the smoothing follows the steady position; sprites do not shake */
                int d = step_x(s_line_sx[y0] - s_line_sx_prev[y0]);
                bool jump = s_line_entering[y0] || abs(d) > SMOOTH_MAX_STEP;
                s_band_dx[b] = jump ? 0 : d;
                s_bm[b] = s_bm_prev[j];
                ease_band(&s_bm[b], s_band_dx[b], jump);
            }
        /* A band seen for the first time starts at rest: its first steps
         * then ease in like any start. */
        if (on && !s_bm[b].valid) ease_band(&s_bm[b], 0, false);
        for (int y = y0; y < y1; ++y) s_line_band[y] = (int8_t)b;
        if (on && y1 - y0 > most) { most = y1 - y0; biggest = b; }
    }
    s_nband = n;
    if (biggest >= 0) s_cam_dx = s_band_dx[biggest];
    s_cam_band = biggest;
}

/* Last frame's sprites (and ghosts: sprites missing for 1-2 frames, kept at
 * their predicted position, so a blinking Ryu or a flickering star is found
 * again with its motion). */
enum { GL_MAX = 128, GL_GHOST_FRAMES = 2 };
typedef struct { int y, x; uint8_t tile, attr, age; } GlSprite;
static GlSprite s_gl_prev[GL_MAX];
/* Each character's eased world motion (like the bands), across and up/down:
 * the soldiers walk in uneven 1,0,1,1,0 px steps, Ryu runs 1,2,1,2, falling
 * items and jumps step unevenly too; drawn as is they hop. The state
 * follows the character from frame to frame through the sprite matches;
 * every piece of a character shares it. */
static BandMotion s_gl_prev_m[GL_MAX], s_gl_prev_my[GL_MAX];   /* parallel to s_gl_prev */
static BandMotion s_gm[64], s_gmy[64];                           /* per slot, this frame */
static int      s_gl_prev_n, s_gliding;
static int8_t   s_gdx[64], s_gdy[64];    /* per slot: its character's movement in the world this frame */
static bool     s_gl_ok[64];

/* The HUD's item icon (the sub-weapon in its box): two sprites at Y 23,
 * X 104 and 112. The game holds them still on screen; matched like a
 * character in world coordinates they looked like they moved against the
 * camera and were drawn up to the scenery's easing (Softest: 6.75 px) to the
 * side - out of their brackets when running (user, Dec 13). In all 138,737
 * recorded frames that spot held only the icon's own tiles (16 tile/flip
 * combinations; characters come near the box in ~14,000 frames, never
 * exactly there). Kept out of the glide: drawn where the game puts them. */
static bool hud_icon(const uint8_t *o) { return o[0] == 23 && (o[3] == 104 || o[3] == 112); }
static int gl_find(int *parent, int i) { while (parent[i] != i) i = parent[i] = parent[parent[i]]; return i; }
/* Two pieces of one character: touching, in the same palette. Ryu
 * (purple), his shadow clones (orange) and a lantern (red) can overlap but
 * are never one character. Measured: a sprite keeps its palette from frame
 * to frame (all tile matches in 6 stages, but 76 of 12,000 in the red
 * sunset stage). */
static bool touching(const uint8_t *a, const uint8_t *b, int h)
{
    return ((a[2] ^ b[2]) & 3) == 0 && abs((int)a[3] - (int)b[3]) <= 8 && abs((int)a[0] - (int)b[0]) <= h;
}

static double motion_speed(const BandMotion *m)
{
    double a = 0;
    for (int i = EASE_MAX - EASE_N; i < EASE_MAX; ++i) a += m->hist[i];
    return a / EASE_N;
}

/* Blades of Steel's player glide, matched in world coordinates (screen
 * position plus the playfield's step). */
static void glide_frame(bool on, int dx)
{
    const uint8_t *oam = cyc_render_oam();
    memset(s_gdx, 0, sizeof(s_gdx));
    memset(s_gdy, 0, sizeof(s_gdy));
    memset(s_gl_ok, 0, sizeof(s_gl_ok));
    memset(s_gm, 0, sizeof(s_gm));
    memset(s_gmy, 0, sizeof(s_gmy));
    s_gliding = 0;
    bool used[GL_MAX] = { false };
    int vis[64], nv = 0;
    for (int slot = 0; slot < 64; ++slot) if (oam[slot * 4] < 0xEF && !hud_icon(oam + slot * 4)) vis[nv++] = slot;
    if (on) {
        int mx[64], my[64], from[64];
        bool has[64];
        for (int i = 0; i < nv; ++i) {
            const uint8_t *o = oam + vis[i] * 4;
            int bd = 1 << 30;
            has[i] = false;
            from[i] = -1;
            for (int j = 0; j < s_gl_prev_n; ++j) {
                const GlSprite *p = &s_gl_prev[j];
                if (p->tile != o[1] || ((p->attr ^ o[2]) & 0xC3)) continue;   /* same tile, flips, palette */
                int ex = o[3] - p->x + dx, ey = o[0] - p->y;
                if (abs(ex) > GL_REACH || abs(ey) > GL_REACH) continue;
                int d = abs(ex) + abs(ey) + p->age * 4;      /* prefer last frame's over a ghost */
                if (d < bd) { bd = d; mx[i] = ex; my[i] = ey; has[i] = true; from[i] = j; }
            }
        }
        int parent[64];
        int h = cyc_render_line_sprite16(120) ? 16 : 8;
        /* Particles (snow, sparks: a sprite with only a few pixels) never
         * join a character: a snowflake drifting past a lantern made the
         * lantern take the snow's motion. They glide on their own. */
        bool solid[64];
        for (int i = 0; i < nv; ++i) {
            const uint8_t *o = oam + vis[i] * 4;
            int ln = clampi(o[0] + 1, 0, NES_H - 1), px = 0;
            bool tall = cyc_render_line_sprite16(ln);
            uint16_t table = cyc_render_line_sprite_table(ln);
            for (int r = 0; r < (tall ? 16 : 8); ++r) {
                uint16_t pat = sprite_pattern(o, tall, table, r);
                for (unsigned bits = cyc_render_chr((uint16_t)(pat + (r & 7))) | cyc_render_chr((uint16_t)(pat + (r & 7) + 8)); bits; bits &= bits - 1) ++px;   /* portable popcount (MSVC) */
            }
            solid[i] = px >= GL_MIN_PIXELS;
        }
        for (int i = 0; i < nv; ++i) parent[i] = i;
        for (int i = 0; i < nv; ++i)
            for (int j = i + 1; j < nv; ++j)
                if (solid[i] && solid[j] && touching(oam + vis[i] * 4, oam + vis[j] * 4, h))
                    parent[gl_find(parent, i)] = gl_find(parent, j);
        for (int r = 0; r < nv; ++r) {
            if (gl_find(parent, r) != r) continue;
            int m = 0, top = -1, topn = 0;
            for (int i = 0; i < nv; ++i) {
                if (gl_find(parent, i) != r || !has[i]) continue;
                ++m;
                int k = 0;
                for (int j = 0; j < nv; ++j)
                    if (gl_find(parent, j) == r && has[j] && mx[j] == mx[i] && my[j] == my[i]) ++k;
                if (k > topn) { topn = k; top = i; }
            }
            BandMotion bm = { 0 }, bmy = { 0 };
            double sx, sy;
            if (m && topn * 100 >= m * GL_AGREE) {
                /* the character's motion state: from the agreeing pieces' last frame */
                for (int i = 0; i < nv && !bm.valid; ++i)
                    if (gl_find(parent, i) == r && has[i] && mx[i] == mx[top] && my[i] == my[top] && s_gl_prev_m[from[i]].valid) {
                        bm = s_gl_prev_m[from[i]];
                        bmy = s_gl_prev_my[from[i]];
                    }
                for (int i = 0; i < nv; ++i) if (gl_find(parent, i) == r && has[i]) used[from[i]] = true;
                sx = mx[top];
                sy = my[top];
            } else {
                /* No agreement: the character changed its picture (a pose,
                 * the lanterns' flame, a spinning star). Follow it by
                 * position: the nearest sprite of last frame, any tile, near
                 * each piece; if they carry a motion state, it keeps gliding
                 * at that speed through the change. */
                int pieces = 0, found = 0;
                for (int i = 0; i < nv; ++i) {
                    if (gl_find(parent, i) != r) continue;
                    ++pieces;
                    const uint8_t *o = oam + vis[i] * 4;
                    int bd = 1 << 30, bj = -1;
                    for (int j = 0; j < s_gl_prev_n; ++j) {
                        const GlSprite *pv = &s_gl_prev[j];
                        if ((pv->attr ^ o[2]) & 3) continue;          /* same palette: not a neighbour's piece */
                        int ex = o[3] - pv->x + dx, ey = o[0] - pv->y;
                        if (abs(ex) > GL_REACH || abs(ey) > GL_REACH) continue;
                        int d = abs(ex) + abs(ey) + pv->age * 4;
                        if (d < bd) { bd = d; bj = j; }
                    }
                    if (bj >= 0 && s_gl_prev_m[bj].valid) {
                        ++found;
                        used[bj] = true;
                        if (!bm.valid) { bm = s_gl_prev_m[bj]; bmy = s_gl_prev_my[bj]; }
                    }
                }
                if (!bm.valid || found * 2 < pieces) continue;
                sx = motion_speed(&bm);
                sy = bmy.valid ? motion_speed(&bmy) : 0;
            }
            ease_band(&bm, sx, false);
            ease_band(&bmy, sy, false);
            for (int i = 0; i < nv; ++i) {
                if (gl_find(parent, i) != r) continue;
                s_gdx[vis[i]] = (int8_t)lround(sx);
                s_gdy[vis[i]] = (int8_t)lround(sy);
                s_gl_ok[vis[i]] = true;
                s_gm[vis[i]] = bm;
                s_gmy[vis[i]] = bmy;
                s_gliding += sx != 0 || sy != 0;
            }
        }
    }
    /* Next frame's list: this frame's sprites, then the ghosts. */
    GlSprite nxt[GL_MAX];
    BandMotion nm[GL_MAX], nmy[GL_MAX];
    int n = 0;
    for (int i = 0; i < nv; ++i) {
        const uint8_t *o = oam + vis[i] * 4;
        nm[n] = s_gm[vis[i]];
        nmy[n] = s_gmy[vis[i]];
        nxt[n++] = (GlSprite){ o[0], o[3], o[1], o[2], 0 };
    }
    for (int j = 0; on && j < s_gl_prev_n && n < GL_MAX; ++j) {
        const GlSprite *p = &s_gl_prev[j];
        if (used[j] || p->age >= GL_GHOST_FRAMES || !s_gl_prev_m[j].valid) continue;
        GlSprite g = *p;
        g.age++;
        g.x += (int)lround(motion_speed(&s_gl_prev_m[j])) - dx;   /* where it would be on screen now */
        g.y += s_gl_prev_my[j].valid ? (int)lround(motion_speed(&s_gl_prev_my[j])) : 0;
        nm[n] = s_gl_prev_m[j];
        nm[n].d0 += nm[n].v;                                     /* its pictures went on gliding */
        nm[n].x += motion_speed(&nm[n]);
        nmy[n] = s_gl_prev_my[j];
        if (nmy[n].valid) { nmy[n].d0 += nmy[n].v; nmy[n].x += motion_speed(&nmy[n]); }
        nxt[n++] = g;
    }
    memcpy(s_gl_prev, nxt, sizeof(GlSprite) * (size_t)n);
    memcpy(s_gl_prev_m, nm, sizeof(BandMotion) * (size_t)n);
    memcpy(s_gl_prev_my, nmy, sizeof(BandMotion) * (size_t)n);
    s_gl_prev_n = n;
}

static void smooth_reset(void)
{
    s_nband = s_nband_prev = 0;
    s_line_have = false;
    memset(s_bm, 0, sizeof(s_bm));
    s_cam_band = -1;
    s_gl_prev_n = 0;
    memset(s_gl_prev_m, 0, sizeof(s_gl_prev_m));
    memset(s_gl_prev_my, 0, sizeof(s_gl_prev_my));
    s_cam_dx = 0;
    s_phase = 0;
    s_soft_prev = s_soft_cur = 0;
}

/* The frame's sprites and the PPU state they need, copied when the picture
 * is prepared, for the in-between pictures. */
static uint8_t  s_snap_oam[256], s_snap_chr[0x2000];
static uint8_t  s_snap_mask[NES_H], s_snap_tall[NES_H];
static uint16_t s_snap_table[NES_H];
static uint32_t s_snap_col[16];
static uint8_t  s_big_op[NES_W * SCALE_MAX * NES_H * SCALE_MAX];
static uint8_t  s_taken[NES_W * SCALE_MAX * NES_H * SCALE_MAX];

static void snapshot_sprites(void)
{
    memcpy(s_snap_oam, cyc_render_oam(), sizeof(s_snap_oam));
    for (int a = 0; a < 0x2000; ++a) s_snap_chr[a] = cyc_render_chr((uint16_t)a);
    for (int y = 0; y < NES_H; ++y) {
        s_snap_mask[y] = cyc_render_line_mask(y);
        s_snap_tall[y] = cyc_render_line_sprite16(y);
        s_snap_table[y] = cyc_render_line_sprite_table(y);
    }
    for (int i = 0; i < 16; ++i) s_snap_col[i] = cyc_render_color(16 + i);
}

/* A sprite's shift (native px) at this phase: its world movement, shown
 * behind at the same eased pace as the camera. Ryu running with the camera
 * (same step) stays exactly where the game puts him on screen, a still
 * enemy moves with the scenery, others in between. Unmatched sprites stay
 * where the game put them. Used by draw_smooth and the GPU layers. */
static void sprite_glide_offset(int slot, double phase, double *gx, double *gy)
{
    *gx = *gy = 0;
    if (!(s_glide && s_gl_ok[slot] && s_present_rate > 60)) return;
    double q = 1.0 - phase;
    const BandMotion *m = &s_gm[slot];
    double own = m->valid ? m->x - (m->d0 + m->v * phase) : s_gdx[slot] * q;
    own = own > SMOOTH_MAX_STEP ? SMOOTH_MAX_STEP : own < -SMOOTH_MAX_STEP ? -SMOOTH_MAX_STEP : own;
    *gx = band_offset(s_cam_band, phase) - own;
    const BandMotion *my = &s_gmy[slot];
    double owny = my->valid ? my->x - (my->d0 + my->v * phase) : s_gdy[slot] * q;
    owny = owny > SMOOTH_MAX_STEP ? SMOOTH_MAX_STEP : owny < -SMOOTH_MAX_STEP ? -SMOOTH_MAX_STEP : owny;
    *gy = -owny;
}

static int floordiv(int a, int k) { return a >= 0 ? a / k : -((-a + k - 1) / k); }

/* An in-between picture (or the frame's own, phase 0): every band shifted
 * back by the part of its step still to come, then every sprite over it. */
static void draw_smooth(uint32_t *out, int ow, int oh, int k, Crop c)
{
    for (int y = 0; y < oh; ++y) {
        uint32_t *o = out + (size_t)y * (size_t)ow;
        uint8_t *bo = s_big_op + (size_t)y * (size_t)ow;
        if (y % k) {                               /* the same native line as the row above */
            memcpy(o, o - ow, (size_t)ow * sizeof(*o));
            memcpy(bo, bo - ow, (size_t)ow);
            continue;
        }
        int yn = c.top + y / k;
        int b = s_line_band[yn];
        double off = (s_present_rate > 60 ? band_offset(b, s_phase) : 0) + shake_off(b);
        int ko = (int)lround(off * k);
        const uint32_t *bg = s_bg + yn * NES_W;
        const uint8_t *op = s_bgop + yn * NES_W;
        int g = c.left * k - ko;
        int sx = floordiv(g, k), rem = g - sx * k;
        for (int x = 0; x < ow; ++x) {
            int cx = sx < 0 ? 0 : sx >= NES_W ? NES_W - 1 : sx;
            o[x] = bg[cx];
            bo[x] = op[cx];
            if (++rem == k) { rem = 0; ++sx; }
        }
    }
    memset(s_taken, 0, (size_t)ow * (size_t)oh);
    for (int i = 0; i < s_nslots; ++i) {
        int slot = s_slots[i];
        const uint8_t *o = s_snap_oam + slot * 4;
        int ytop = o[0] + 1;
        int ln = clampi(ytop, 0, NES_H - 1);
        if (!(s_snap_mask[ln] & 0x10)) continue;
        bool tall = s_snap_tall[ln];
        uint16_t table = s_snap_table[ln];
        int rows = tall ? 16 : 8;
        double gx = 0, gy = 0;
        sprite_glide_offset(slot, s_phase, &gx, &gy);
        int x0 = o[3] * k + (int)lround(gx * k) - c.left * k;
        int y0 = ytop * k + (int)lround(gy * k) - c.top * k;
        unsigned attr = o[2];
        for (int r = 0; r < rows; ++r) {
            int row = (attr & 0x80) ? rows - 1 - r : r;
            uint16_t pattern = sprite_pattern(o, tall, table, row);
            uint8_t lo = s_snap_chr[(pattern + (row & 7)) & 0x1FFF];
            uint8_t hi = s_snap_chr[(pattern + (row & 7) + 8) & 0x1FFF];
            if (!(lo | hi)) continue;
            for (int cc = 0; cc < 8; ++cc) {
                int bit = (attr & 0x40) ? cc : 7 - cc;
                int v = ((lo >> bit) & 1) | (((hi >> bit) & 1) << 1);
                if (!v) continue;
                uint32_t colour = s_snap_col[(attr & 3) * 4 + v];
                for (int yy = y0 + r * k; yy < y0 + (r + 1) * k; ++yy) {
                    if (yy < 0 || yy >= oh) continue;
                    for (int xx = x0 + cc * k; xx < x0 + (cc + 1) * k; ++xx) {
                        if (xx < 0 || xx >= ow) continue;
                        size_t at = (size_t)yy * (size_t)ow + (size_t)xx;
                        if (s_taken[at]) continue;
                        s_taken[at] = 1;
                        if ((attr & 0x20) && s_big_op[at]) continue;
                        out[at] = colour;
                    }
                }
            }
        }
    }
}

static void present_phase(void *ctx, double phase)
{
    (void)ctx;
    s_phase = phase;
}

static long s_prep_count;   /* prepare() calls: a state load re-prepares the same frame */
static void prepare(void)
{
    ++s_prep_count;
    s_prepared = s_frame;
    s_have_comp = false;
    if (!grab_native()) return;
    if (count_bands() >= CINEMA_BANDS) return;           /* cinema: as the NES drew it */
    bool smooth = (s_present_rate > 60 && s_nband > 0) || shake_active();
    if (s_unlimit || smooth) s_have_comp = compose(s_unlimit ? s_order : 0);
    if (s_have_comp && smooth) snapshot_sprites();
}

static int s_plain;   /* --plain 1: the engine's own picture, as before step 1 */

/* HideMouse ([Game], default 1; from Ninja Gaiden 1): the pointer hides after
 * 2 s still over the window and comes back when moved. Called on the window
 * thread with every picture (present and present_layers). The pointer is
 * swapped for a blank (transparent) one, not turned off: in NG1
 * SDL_ShowCursor(SDL_DISABLE) made the emulation thread's frames 10 -> 25 ms
 * for as long as the pointer was hidden (KDE Wayland fullscreen; most
 * in-between pictures dropped, the fence shook). */
static int s_hide_mouse = 1;
static void mouse_idle(void)
{
#ifdef CYC_WITH_SDL
    static int last_x = -1, last_y = -1, hidden;
    static Uint32 moved;
    static SDL_Cursor *blank;
    int x, y;
    SDL_GetMouseState(&x, &y);           /* window-relative: reliable on Wayland */
    Uint32 now = SDL_GetTicks();
    if (x != last_x || y != last_y || !s_hide_mouse) {
        last_x = x; last_y = y; moved = now;
        if (hidden) { SDL_SetCursor(SDL_GetDefaultCursor()); hidden = 0; }
    } else if (!hidden && now - moved > 2000) {
        if (!blank) {
            static const Uint8 data[1] = { 0 }, mask[1] = { 0 };   /* 8 x 1, all transparent */
            blank = SDL_CreateCursor(data, mask, 8, 1, 0, 0);
        }
        if (blank) { SDL_SetCursor(blank); hidden = 1; }
        else s_hide_mouse = 0;           /* no blank pointer: leave it shown */
    }
#endif
}

static const uint32_t *present(void *ctx, int *width, int *height)
{
    (void)ctx;
    mouse_idle();
    if (s_plain) return NULL;
    if (s_prepared != s_frame) prepare();
    if (s_prepared != s_frame) return NULL;
    const uint32_t *src = s_have_comp ? s_comp : s_native;
    int k = s_scale;
    Crop c = s_crop;
    int ow = (NES_W - c.left - c.right) * k, oh = (NES_H - c.top - c.bottom) * k;
    if (ow <= 0 || oh <= 0) return NULL;
    if (s_have_comp && ((s_present_rate > 60 && s_nband > 0) || shake_active())) {
        draw_smooth(s_big, ow, oh, k, c);
        *width = ow;
        *height = oh;
        return s_big;
    }
    for (int y = 0; y < oh; ++y) {
        const uint32_t *row = src + (c.top + y / k) * NES_W + c.left;
        uint32_t *out = s_big + (size_t)y * (size_t)ow;
        for (int x = 0; x < ow; ++x) out[x] = row[x / k];
    }
    *width = ow;
    *height = oh;
    return s_big;
}

/* ---- still softening (config StillSoften, menu Picture -> Still softening) ----
 * From Final Fantasy Mystic Quest and Ninja Gaiden 1 (Dec 13,
 * ~/Projects/EasyOnTheEyes_StillSoften.txt; NG1 user: "this solves the issue").
 * On an LED the picture looks a little soft while it scrolls (sample-and-hold:
 * the eye follows the motion while each picture is held) and razor sharp the
 * moment it stops: a small flash/blur at every start and stop - the Act 1-1
 * fence. Still softening removes the switch from the other side: still, the
 * playfield gets a very light blur (the engine's layer_soften: 3x3, 1-2-1);
 * as the camera speeds up it fades out, and it fades back in as it slows.
 * The speed is the SHOWN camera's (the eased band motion, s_bm[].v): with
 * Softest it ramps over 8 frames, so the blur fades with it. A limit of a
 * sixth of the strength per frame keeps it smooth with Quick easing, and
 * in-between pictures blend from last frame's value to this one's. The HUD
 * (lines 0-47) stays sharp. NG2 has no up/down scenery easing: sideways
 * speed only (climbing: the scenery hops at 60 anyway). Cinema scenes and
 * boss rooms with a locked camera count as still (softened). Only with
 * 120-240 pictures on the GPU layers. Env NG2_STILL_SOFT=0..100 overrides
 * the setting for one run. */
static const double SOFT_SPEED_REF = 1.0;        /* px a frame of camera at which the blur is gone */

static void soften_frame(void)
{
    s_soft_prev = s_soft_cur;
    double strength = s_soft / 100.0, target = 0;
    if (strength > 0 && s_present_rate > 60) {
        double sp = 0;
        if (s_cam_band >= 0 && s_bm[s_cam_band].valid) sp = fabs(s_bm[s_cam_band].v);
        target = strength * (1.0 - fmin(1.0, sp / SOFT_SPEED_REF));
    }
    double lim = strength > 0 ? strength / 6.0 : 1.0;
    double d = target - s_soft_cur;
    s_soft_cur += d > lim ? lim : d < -lim ? -lim : d;
    if (s_soft_cur < 0.001) s_soft_cur = 0;
    /* the HUD: lines above the playfield band, when the game has one */
    s_soft_top_line = 0;
    for (int b = 1; b < s_nband; ++b)
        if (s_band[b].start == HUD_SPLIT_LINE) { s_soft_top_line = HUD_SPLIT_LINE; break; }
    /* The HUD without a visible split: the camera at X 0 (stage starts) and
     * the boss rooms (camera locked: one band for the whole fight) show the
     * HUD at Y 192-239 and the playfield from the lower nametable (Y 240) at
     * line 48, continuing it. Cinema scenes start at Y 0. (Recorded play:
     * segment 6 frames 0-319, boss rooms 184 / 262.) */
    if (!s_soft_top_line && (cyc_render_line_mask(0) & 0x08) && (cyc_render_line_mask(HUD_SPLIT_LINE) & 0x08)
        && cyc_render_line_scroll_y(0) == 192 && cyc_render_line_scroll_y(HUD_SPLIT_LINE) == 240)
        s_soft_top_line = HUD_SPLIT_LINE;
}

/* ---- GPU layers (engine present_layers; ported from Ninja Gaiden 1 / Mega Man 2, Dec 13) ----
 * draw_smooth draws every in-between picture on the CPU at 4x and the window
 * uploads it whole, 4 times a frame. Instead the CPU builds a few native-size
 * layers once a frame (ly_build) and the graphics card places them for every
 * picture at whole picture-pixel positions (ly_layers), back to front:
 *   BG   the background: one layer per run of screen lines on the same scroll
 *        band (the HUD, the train's layers), moved by that band's offset
 *        (+ shake), clipped to its rows. 16 extra columns each side repeat
 *        the edge column, as draw_smooth does (NG1's layers left black there:
 *        Screen shake can add to the easing's 8 px).
 *   SB*  sprites behind the background, one layer per glide group
 *   BGO  the background's opaque pixels again (only when there are SB layers)
 *   SF*  sprites in front, one layer per glide group
 * A glide group: sprites whose offsets agree at phases 0, 1/4 .. 1. Overlaps
 * follow draw_smooth (the nearer sprite in s_slots order wins): a farther
 * sprite's pixel is left out of its layer when that layer is drawn above the
 * nearer one's, kept when below. Not smoothing (60 pictures, cinema): the
 * frame's picture as one native layer, uploaded once a frame.
 * NG2 has no up/down scenery easing, so every background row comes from its
 * own line (NG1's clamped edge rows are not needed here).
 * Env CYC_GPU_LAYERS=0 (engine) turns it off; LinearFilter on: the engine
 * uses present() instead.
 * NG2_LAYER_CHECK=1: every 60th frame (phase 0, 1/4, 1/2, 3/4 in turn) the
 * CPU composes the layers and compares them with draw_smooth's picture
 * (stderr "[ng2 layers] check ..."; the first 12 with differences as
 * ng2layer-N-cpu.ppm / -gpu.ppm in the working folder). The check costs
 * 10-15 ms: never judge smoothness with it on. */
enum { LY_PH = 5, LY_MAXG = 40, LY_RUNS = 24, LY_PAD = 16, LY_BG_W = NES_W + 2 * LY_PAD,
       LY_SPR_W = NES_W + 16, LY_SPR_H = NES_H + 32,
       LY_OWN_M = 32, LY_OWN_W = NES_W + 2 * LY_OWN_M, LY_OWN_H = NES_H + 2 * LY_OWN_M + 32,
       LY_SLOT_PIC = 0, LY_SLOT_BG = 1, LY_SLOT_BGO = 2, LY_SLOT_SPR = 3 };
typedef struct { double gx[LY_PH], gy[LY_PH]; bool behind; int rep, x0, y0, x1, y1; } LyGroup;
typedef struct { int b, y0, y1; } LyRun;
static uint32_t s_ly_bg[LY_BG_W * NES_H], s_ly_bgo[LY_BG_W * NES_H], s_ly_pic[NES_W * NES_H];
static uint32_t s_ly_spr[LY_MAXG][LY_SPR_W * LY_SPR_H];
static uint8_t  s_ly_own[LY_OWN_W * LY_OWN_H];
static LyGroup  s_ly_g[LY_MAXG];
static int      s_ly_ng, s_ly_nbehind, s_ly_order[LY_MAXG], s_ly_ig[64];
static LyRun    s_ly_run[LY_RUNS];
static int      s_ly_nrun;
static bool     s_ly_ok, s_ly_smooth;
static long     s_ly_built = -1;
static uint64_t s_ly_ver;

static bool ly_smoothing(void) { return s_have_comp && ((s_present_rate > 60 && s_nband > 0) || shake_active()); }

/* Once a frame (the first picture after prepare). */
static void ly_build(void)
{
    s_ly_ok = false;
    ++s_ly_ver;
    s_ly_smooth = ly_smoothing();
    if (!s_ly_smooth) {
        const uint32_t *src = s_have_comp ? s_comp : s_native;
        for (int i = 0; i < NES_W * NES_H; ++i) s_ly_pic[i] = src[i] | 0xFF000000u;
        s_ly_ok = true;
        return;
    }
    Crop c = s_crop;
    s_ly_nrun = 0;
    for (int y = c.top; y <= NES_H - 1 - c.bottom; ++y) {
        int b = s_line_band[y];
        if (s_ly_nrun && s_ly_run[s_ly_nrun - 1].b == b) { s_ly_run[s_ly_nrun - 1].y1 = y; continue; }
        if (s_ly_nrun == LY_RUNS) return;
        s_ly_run[s_ly_nrun++] = (LyRun){ b, y, y };
    }
    /* glide groups, in order of their nearest sprite */
    static const double ph[LY_PH] = { 0, 0.25, 0.5, 0.75, 1 };
    s_ly_ng = 0;
    for (int i = 0; i < s_nslots; ++i) {
        s_ly_ig[i] = -1;
        int slot = s_slots[i];
        const uint8_t *o = s_snap_oam + slot * 4;
        int ytop = o[0] + 1, ln = clampi(ytop, 0, NES_H - 1);
        if (!(s_snap_mask[ln] & 0x10)) continue;
        LyGroup t;
        memset(&t, 0, sizeof t);
        t.behind = (o[2] & 0x20) != 0;
        for (int p = 0; p < LY_PH; ++p) sprite_glide_offset(slot, ph[p], &t.gx[p], &t.gy[p]);
        int g;
        for (g = 0; g < s_ly_ng; ++g) {
            const LyGroup *G = &s_ly_g[g];
            if (G->behind != t.behind) continue;
            int p;
            for (p = 0; p < LY_PH; ++p)
                if (fabs(G->gx[p] - t.gx[p]) > 1e-6 || fabs(G->gy[p] - t.gy[p]) > 1e-6) break;
            if (p == LY_PH) break;
        }
        if (g == s_ly_ng) {
            if (s_ly_ng == LY_MAXG) return;
            t.rep = slot; t.x0 = t.y0 = 1 << 20; t.x1 = t.y1 = -1;
            s_ly_g[s_ly_ng++] = t;
        }
        LyGroup *G = &s_ly_g[g];
        int rows = s_snap_tall[ln] ? 16 : 8;
        if (o[3] < G->x0) G->x0 = o[3];
        if (o[3] + 8 > G->x1) G->x1 = o[3] + 8;
        if (ytop < G->y0) G->y0 = ytop;
        if (ytop + rows > G->y1) G->y1 = ytop + rows;
        s_ly_ig[i] = g;
    }
    int rank[LY_MAXG], n = 0;
    s_ly_nbehind = 0;
    for (int pass = 0; pass < 2; ++pass)            /* behind, then in front; nearest last */
        for (int g = s_ly_ng - 1; g >= 0; --g)
            if (s_ly_g[g].behind == (pass == 0)) { rank[g] = n; s_ly_order[n++] = g; s_ly_nbehind += pass == 0; }
    for (int g = 0; g < s_ly_ng; ++g) {
        const LyGroup *G = &s_ly_g[g];
        for (int y = G->y0; y < G->y1; ++y) memset(s_ly_spr[g] + y * LY_SPR_W + G->x0, 0, (size_t)(G->x1 - G->x0) * 4);
    }
    memset(s_ly_own, 0, sizeof s_ly_own);
    for (int i = 0; i < s_nslots; ++i) {
        int g = s_ly_ig[i];
        if (g < 0) continue;
        const uint8_t *o = s_snap_oam + s_slots[i] * 4;
        int ytop = o[0] + 1, ln = clampi(ytop, 0, NES_H - 1);
        bool tall = s_snap_tall[ln];
        uint16_t table = s_snap_table[ln];
        int rows = tall ? 16 : 8;
        unsigned attr = o[2];
        int dx = (int)lround(s_ly_g[g].gx[0]), dy = (int)lround(s_ly_g[g].gy[0]);   /* where it is at phase 0 */
        uint32_t *buf = s_ly_spr[g];
        for (int r = 0; r < rows; ++r) {
            int row = (attr & 0x80) ? rows - 1 - r : r;
            uint16_t pattern = sprite_pattern(o, tall, table, row);
            uint8_t lo = s_snap_chr[(pattern + (row & 7)) & 0x1FFF];
            uint8_t hi = s_snap_chr[(pattern + (row & 7) + 8) & 0x1FFF];
            if (!(lo | hi)) continue;
            for (int cc = 0; cc < 8; ++cc) {
                int bit = (attr & 0x40) ? cc : 7 - cc;
                int v = ((lo >> bit) & 1) | (((hi >> bit) & 1) << 1);
                if (!v) continue;
                int nx = o[3] + cc, ny = ytop + r;
                uint32_t *px = buf + ny * LY_SPR_W + nx;
                if (*px) continue;                               /* a nearer sprite of the same group */
                int sx = nx + dx + LY_OWN_M, sy = ny + dy + LY_OWN_M;
                uint8_t *own = sx >= 0 && sx < LY_OWN_W && sy >= 0 && sy < LY_OWN_H ? &s_ly_own[sy * LY_OWN_W + sx] : NULL;
                if (own && *own) {
                    int og = s_ly_ig[*own - 1];
                    if (og == g || rank[g] > rank[og]) continue; /* drawn above the nearer one: left out */
                } else if (own) *own = (uint8_t)(i + 1);
                *px = s_snap_col[(attr & 3) * 4 + v] | 0xFF000000u;
            }
        }
    }
    for (int y = 0; y < NES_H; ++y)
        for (int x = 0; x < LY_BG_W; ++x) {
            int i = y * NES_W + clampi(x - LY_PAD, 0, NES_W - 1);   /* edge columns repeated, as draw_smooth */
            uint32_t v = s_bg[i] | 0xFF000000u;
            s_ly_bg[y * LY_BG_W + x] = v;
            if (s_ly_nbehind) s_ly_bgo[y * LY_BG_W + x] = s_bgop[i] ? v : 0;
        }
    s_ly_ok = true;
}

/* One layer clipped to picture rows cy0..cy1-1; -1 once max is exceeded. */
static int ly_put(CycLayer *L, int n, int max, const uint32_t *px, int w, int h, int stride, unsigned slot,
                  uint64_t ver, double x, double y, int k, int cy0, int cy1, int ow, int oh)
{
    if (n < 0) return n;
    if (cy0 < 0) cy0 = 0;
    if (cy1 > oh) cy1 = oh;
    if (cy1 <= cy0 || w <= 0 || h <= 0) return n;
    if (n >= max) return -1;
    L[n] = (CycLayer){ .pixels = px, .width = w, .height = h, .stride = stride, .slot = slot, .version = ver,
                       .x = (float)x, .y = (float)y, .scale = (float)k,
                       .clip_x = 0, .clip_y = cy0, .clip_w = ow, .clip_h = cy1 - cy0 };
    return n + 1;
}

static int ly_background(CycLayer *L, int n, int max, bool opaque, int k, Crop c, int ow, int oh)
{
    const uint32_t *px = opaque ? s_ly_bgo : s_ly_bg;
    unsigned sl = opaque ? LY_SLOT_BGO : LY_SLOT_BG;
    for (int r = 0; r < s_ly_nrun; ++r) {
        const LyRun *R = &s_ly_run[r];
        int b = R->b;
        double off = (s_present_rate > 60 ? band_offset(b, s_phase) : 0) + shake_off(b);
        /* whole picture pixels, rounded as draw_smooth rounds them (lround):
         * the graphics card would round half-way positions the other way */
        int ko = (int)lround(off * k);
        double X = (double)(-(c.left + LY_PAD) * k + ko), Y0 = (double)(-c.top * k);
        int ya = (R->y0 - c.top) * k, yb = (R->y1 + 1 - c.top) * k;
        n = ly_put(L, n, max, px, LY_BG_W, NES_H, LY_BG_W, sl, s_ly_ver, X, Y0, k, ya, yb, ow, oh);
    }
    return n;
}

static int ly_sprites(CycLayer *L, int n, int max, int j, int k, Crop c, int ow, int oh)
{
    int g = s_ly_order[j];
    const LyGroup *G = &s_ly_g[g];
    double gx = 0, gy = 0;
    sprite_glide_offset(G->rep, s_phase, &gx, &gy);
    return ly_put(L, n, max, s_ly_spr[g] + G->y0 * LY_SPR_W + G->x0, G->x1 - G->x0, G->y1 - G->y0, LY_SPR_W,
                  (unsigned)(LY_SLOT_SPR + g), s_ly_ver, (double)((G->x0 - c.left) * k + lround(gx * k)),
                  (double)((G->y0 - c.top) * k + lround(gy * k)), k, 0, oh, ow, oh);
}

/* This picture's layers (at s_phase), back to front; 0: use present(). */
static int ly_layers(CycLayer *L, int max, int *pw, int *ph)
{
    int k = s_scale;
    Crop c = s_crop;
    int ow = (NES_W - c.left - c.right) * k, oh = (NES_H - c.top - c.bottom) * k;
    if (ow <= 0 || oh <= 0) return 0;
    *pw = ow;
    *ph = oh;
    if (!s_ly_smooth)
        return ly_put(L, 0, max, s_ly_pic + c.top * NES_W + c.left, NES_W - c.left - c.right, NES_H - c.top - c.bottom,
                      NES_W, LY_SLOT_PIC, s_ly_ver, 0, 0, k, 0, oh, ow, oh);
    int n = ly_background(L, 0, max, false, k, c, ow, oh);
    if (s_ly_nbehind) {
        for (int j = 0; j < s_ly_nbehind; ++j) n = ly_sprites(L, n, max, j, k, c, ow, oh);
        n = ly_background(L, n, max, true, k, c, ow, oh);
    }
    for (int j = s_ly_nbehind; j < s_ly_ng; ++j) n = ly_sprites(L, n, max, j, k, c, ow, oh);
    return n < 0 ? 0 : n;
}

/* ---- the layers' self-check (NG2_LAYER_CHECK=1) ---- */
static uint32_t s_ck_gpu[NES_W * SCALE_MAX * NES_H * SCALE_MAX];
static int s_ck_on = -1, s_ck_dumps;

static void ppm_write(const char *name, const uint32_t *px, int w, int h)
{
    FILE *f = fopen(name, "wb");
    if (!f) return;
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    for (size_t i = 0; i < (size_t)w * (size_t)h; ++i) { uint8_t b[3] = { (uint8_t)(px[i] >> 16), (uint8_t)(px[i] >> 8), (uint8_t)px[i] }; fwrite(b, 1, 3, f); }
    fclose(f);
}

/* The layers as the graphics card draws them (nearest: a picture pixel shows
 * the layer pixel under its centre). */
static void ly_compose_cpu(const CycLayer *L, int n, uint32_t *out, int ow, int oh)
{
    for (size_t i = 0; i < (size_t)ow * (size_t)oh; ++i) out[i] = 0xFF000000u;
    for (int i = 0; i < n; ++i) {
        const CycLayer *l = &L[i];
        int x0 = 0, y0 = 0, x1 = ow, y1 = oh;
        if (l->clip_w > 0 && l->clip_h > 0) { x0 = l->clip_x; y0 = l->clip_y; x1 = x0 + l->clip_w; y1 = y0 + l->clip_h; }
        if (x0 < 0) x0 = 0;
        if (y0 < 0) y0 = 0;
        if (x1 > ow) x1 = ow;
        if (y1 > oh) y1 = oh;
        double sc = l->scale > 0 ? l->scale : 1;
        for (int y = y0; y < y1; ++y) {
            int ty = (int)floor((y + 0.5 - l->y) / sc);
            if (ty < 0 || ty >= l->height) continue;
            const uint32_t *row = l->pixels + (size_t)ty * (size_t)l->stride;
            for (int x = x0; x < x1; ++x) {
                int tx = (int)floor((x + 0.5 - l->x) / sc);
                if (tx < 0 || tx >= l->width) continue;
                uint32_t v = row[tx];
                if (v >> 24) out[(size_t)y * (size_t)ow + (size_t)x] = v;
            }
        }
    }
}

static void ly_check(const CycLayer *L, int n, int ow, int oh)
{
    draw_smooth(s_big, ow, oh, s_scale, s_crop);
    ly_compose_cpu(L, n, s_ck_gpu, ow, oh);
    long bad = 0, first = -1;
    for (size_t i = 0; i < (size_t)ow * (size_t)oh; ++i)
        if ((s_big[i] & 0xFFFFFFu) != (s_ck_gpu[i] & 0xFFFFFFu)) { if (first < 0) first = (long)i; ++bad; }
    fprintf(stderr, "[ng2 layers] check frame %ld phase %.2f: %ld of %ld pixels differ (layers %d, groups %d, behind %d, runs %d)",
            s_frame, s_phase, bad, (long)ow * oh, n, s_ly_ng, s_ly_nbehind, s_ly_nrun);
    if (bad) fprintf(stderr, " first at (%ld,%ld)", first % ow, first / ow);
    fputc('\n', stderr);
    if (bad && s_ck_dumps < 12) {
        char name[64];
        snprintf(name, sizeof name, "ng2layer-%d-cpu.ppm", s_ck_dumps); ppm_write(name, s_big, ow, oh);
        snprintf(name, sizeof name, "ng2layer-%d-gpu.ppm", s_ck_dumps); ppm_write(name, s_ck_gpu, ow, oh);
        ++s_ck_dumps;
    }
}

static long s_ly_prep_seen = -1;
static int present_layers(void *ctx, CycLayer *layers, int max, int *width, int *height)
{
    (void)ctx;
    mouse_idle();
    if (s_plain) return 0;
    if (s_prepared != s_frame) prepare();
    if (s_prepared != s_frame) return 0;
    if (s_ly_built != s_prep_count || s_ly_prep_seen != s_frame) {
        ly_build();
        s_ly_built = s_prep_count;
        s_ly_prep_seen = s_frame;
    }
    int n = s_ly_ok ? ly_layers(layers, max, width, height) : 0;
    {   /* still softening for this picture (in-between: last frame's value -> this one's) */
        double sf = s_soft_prev + (s_soft_cur - s_soft_prev) * s_phase;
        s_extras.layer_soften = n > 0 && s_present_rate > 60 ? (float)sf : 0.0f;
        s_extras.layer_soften_top = s_soft_top_line > s_crop.top ? (s_soft_top_line - s_crop.top) * s_scale : 0;
    }
    if (n > 0 && s_ly_smooth && s_frame % 60 == 0) {
        /* one picture of the frame, a different phase each time (0, 1/4, 1/2, 3/4) */
        long seq = s_frame / 60;
        if (fabs(s_phase - 0.25 * (double)(seq % 4)) < 0.05) {
            if (s_ck_on < 0) { const char *e = getenv("NG2_LAYER_CHECK"); s_ck_on = e && e[0] == '1'; }
            if (s_ck_on) ly_check(layers, n, *width, *height);
        }
    }
    return n;
}

/* The redrawn picture in the game's own order must equal the NES's picture
 * on every line with 8 sprites or fewer. Returns the mismatched pixels;
 * *lines gets the number of lines compared. */
static int sprite_check(int *lines)
{
    *lines = 0;
    if (!grab_native() || !compose(0)) return -1;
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
    char steps[MAX_PF_BANDS * 5 + 8] = "";
    size_t sl = 0;
    for (int b = 0; b < s_nband; ++b) sl += (size_t)snprintf(steps + sl, sizeof steps - sl, "%s%d", b ? "," : "", s_band_dx[b]);
    fprintf(s_scroll_log, "%6ld  %2d  %2d  %2d %s  check %d/%d  steps %s  cam %d  glide %d\n", f, n, busiest_line(), bands, buf,
            bad, lines, sl ? steps : "-", s_cam_dx, s_gliding);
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
    else if (!strcmp(key, "PresentRate"))  { s_present_rate = s_rate_saved = clampi(v, 0, 1000); s_rate_in_config = true; }
    else if (!strcmp(key, "CharGlide"))      s_glide = s_glide_saved = clampi(v, 0, 1);
    else if (!strcmp(key, "EmuThread"))      s_thread = s_thread_saved = clampi(v, 0, 1);
    else if (!strcmp(key, "ScreenShake"))    s_shake = s_shake_saved = clampi(v, 0, 1);
    else if (!strcmp(key, "CameraEasing"))   s_ease = s_ease_saved = clampi(v, 0, 2);
    else if (!strcmp(key, "HideMouse"))      s_hide_mouse = clampi(v, 0, 1);
    else if (!strcmp(key, "StillSoften"))    s_soft = s_soft_saved = clampi(v, 0, 100);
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
    fprintf(f, "PresentRate = %d\n", s_rate_saved);
    fprintf(f, "CharGlide = %d\n", s_glide_saved);
    fprintf(f, "EmuThread = %d\n", s_thread_saved);
    fprintf(f, "ScreenShake = %d\n", s_shake_saved);
    fprintf(f, "CameraEasing = %d\n", s_ease_saved);
    fprintf(f, "StillSoften = %d\n", s_soft_saved);
    fprintf(f, "HideMouse = %d\n", s_hide_mouse);
}

static void power_on(void *ctx)
{
    (void)ctx;
    {   /* a fresh config: 240 pictures, VSync and linear filter off (see s_rate_in_config) */
        static int once;
        if (!once++ && !s_rate_in_config) {
            s_present_rate = s_rate_saved = 240;
            s_extras.present_rate = 240;
            if (NG2_HAVE_DISPLAY_SET) cyc_host_display_set(0, -1, 0);
            fprintf(stderr, "[ng2] fresh settings: 240 pictures a second, VSync off\n");
        }
    }
    {
        static int told;
        const char *e = getenv("NG2_STILL_SOFT");
        if (e && *e) s_soft = clampi(atoi(e), 0, 100);   /* this run only; config keeps its own */
        if (!told++) fprintf(stderr, "[ng2] still softening %d%%%s\n", s_soft,
                             s_soft ? (s_present_rate > 60 ? "" : " (off: needs 120-240 pictures a second)") : " (off)");
    }
    s_frame = 0;
    s_prepared = -1;
    smooth_reset();
    if (s_scroll_log) { fprintf(s_scroll_log, "# power on\n"); fflush(s_scroll_log); }
}

static void state_loaded(void *ctx)
{
    (void)ctx;
    s_prepared = -1;
    smooth_reset();
    if (s_scroll_log) { fprintf(s_scroll_log, "# state loaded at frame %ld\n", s_frame); fflush(s_scroll_log); }
}

static void frame_end(void *ctx)
{
    (void)ctx;
    long f = s_frame++;
    s_phase = 0;
    s_extras.present_rate = (unsigned)s_present_rate;
    bands_frame();
    soften_frame();
    glide_frame(s_nband > 0, s_cam_dx);
    static bool capture_on;
    if (!capture_on) {
        cyc_render_capture_background(true);   /* whole from the next frame */
        capture_on = true;
    }
    if (s_scroll_log) { write_scroll(f); fflush(s_scroll_log); }
    s_extras.present_from_snapshot = s_thread && s_present_rate > 60;
    if (s_present_rate > 60) prepare();   /* now, while the machine is idle: in-between
                                             pictures may be drawn while the next frame runs */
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
    { "--present-rate",    true, "N: pictures per second, e.g. 120 or 180 (0: one per frame)" },
    { "--screen-shake",    true, "0|1: hold the screen steady when the game shakes it / shake as the game" },
    { "--emu-thread",      true, "0|1: next frame on a second core during in-between pictures" },
    { "--camera-easing",   true, "0|1|2: scenery easing Quick / Gentle / Softest (with --present-rate)" },
    { "--char-glide",      true, "0|1: characters glide between frames (with --present-rate)" },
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
    if (!strcmp(name, "--present-rate")) {
        if (!parse_int(value, 0, 1000, &s_present_rate)) return false;
        s_extras.present_rate = (unsigned)s_present_rate;
        return true;
    }
    if (!strcmp(name, "--screen-shake"))    return parse_int(value, 0, 1, &s_shake);
    if (!strcmp(name, "--emu-thread"))      return parse_int(value, 0, 1, &s_thread);
    if (!strcmp(name, "--char-glide"))      return parse_int(value, 0, 1, &s_glide);
    if (!strcmp(name, "--camera-easing"))   return parse_int(value, 0, 2, &s_ease);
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

static const char *const RATE_CHOICES[] = { "60 (off)", "120", "180", "240" };
static const int RATE_VALUES[] = { 0, 120, 180, 240 };
static const char *const SOFT_CHOICES[] = { "Off", "Light (30%)", "Medium (40%)", "Strong (50%)" };
static const int SOFT_VALUES[] = { 0, 30, 40, 50 };
static const char *const EASE_CHOICES[] = { "Quick", "Gentle", "Softest" };
static const char *const ORDER_CHOICES[] = { "Game's order", "Lower on screen in front" };
static const char *const CROP_CHOICES[] = { "Off", "Standard", "More", "Custom (config.ini)" };
static const Crop CROP_PRESETS[] = { { 0, 0, 0, 0 }, { 8, 8, 8, 8 }, { 12, 12, 12, 12 } };

static const RecompRuntimeUiItem s_menu[] = {
    { "ng2.rate", "Smooth motion", "Pictures per second",
      "Extra pictures between the NES's 60 frames: the scenery (each layer of the train on its own) and "
      "the characters glide a fraction of a pixel in each. 180 suits a 240 Hz FreeSync monitor.",
      RECOMP_RUNTIME_UI_CHOICE, 0, 3, 1, RATE_CHOICES, 4, RATE_VALUES },
    { "ng2.glide", "Smooth motion", "Character glide",
      "With 120/180/240 pictures per second, Ryu and the enemies glide between the game's positions "
      "instead of hopping. Off: they stay where the game put them on screen.",
      RECOMP_RUNTIME_UI_BOOL, 0, 1, 1, NULL, 0, NULL },
    { "ng2.ease", "Smooth motion", "Camera easing",
      "How the scenery starts and stops moving between the game's positions. Softest: the camera "
      "speeds up and slows down over 8 frames, so fences and fine patterns don't flash on an LED "
      "monitor at every start and stop. Quick: almost at once, like the game.",
      RECOMP_RUNTIME_UI_CHOICE, 0, 2, 1, EASE_CHOICES, 3, NULL },
    { "ng2.thread", "Smooth motion", "Second core",
      "Runs the next NES frame on a second CPU core while the in-between pictures are shown, so they "
      "are evenly spaced and none are skipped. Off: one core (pictures can only come after each frame).",
      RECOMP_RUNTIME_UI_BOOL, 0, 1, 1, NULL, 0, NULL },
    { "ng2.shake", "Picture", "Screen shake",
      "Some bosses shake the whole screen when they land or are hit. Off: the scenery holds still "
      "(Ryu and the enemies are never shaken by the game). On: as the game.",
      RECOMP_RUNTIME_UI_BOOL, 0, 1, 1, NULL, 0, NULL },
    { "ng2.unlimit", "Picture", "No sprite flicker",
      "Draws every sprite every frame instead of the NES's 8 per line, so enemies, Ryu and his "
      "shadow clones stop flickering.",
      RECOMP_RUNTIME_UI_BOOL, 0, 1, 1, NULL, 0, NULL },
    { "ng2.order", "Picture", "Overlapping sprites",
      "Which sprite is in front where two overlap (with No sprite flicker on).",
      RECOMP_RUNTIME_UI_CHOICE, 0, 1, 1, ORDER_CHOICES, 2, NULL },
    { "ng2.soft", "Picture", "Still softening",
      "For LED/LCD monitors: when the screen is still, the playfield is softened very slightly; it fades "
      "out as the camera speeds up and back in as it slows. Starting and stopping then never switches "
      "the picture from soft (moving) to razor sharp (still) - the flash on the fences. The status bar "
      "stays sharp. Needs 120-240 pictures a second. Off: always sharp.",
      RECOMP_RUNTIME_UI_CHOICE, 0, 3, 1, SOFT_CHOICES, 4, SOFT_VALUES },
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
    else if (key_is(it, "ng2.rate")) {
        *out = 0;
        for (int i = 0; i < 4; ++i) if (RATE_VALUES[i] == s_present_rate) *out = RATE_VALUES[i];
    }
    else if (key_is(it, "ng2.glide")) *out = s_glide;
    else if (key_is(it, "ng2.thread")) *out = s_thread;
    else if (key_is(it, "ng2.ease")) *out = s_ease;
    else if (key_is(it, "ng2.shake")) *out = s_shake;
    else if (key_is(it, "ng2.order")) *out = s_order;
    else if (key_is(it, "ng2.soft")) {
        *out = 0;
        for (int i = 0; i < 4; ++i) if (SOFT_VALUES[i] == s_soft) *out = SOFT_VALUES[i];
    }
    else if (key_is(it, "ng2.crop")) *out = crop_preset();
    else return 0;
    return 1;
}

static int menu_set(void *ctx, const RecompRuntimeUiItem *it, int v)
{
    (void)ctx;
    if (key_is(it, "ng2.unlimit")) { s_unlimit = s_unlimit_saved = v != 0; s_prepared = -1; }
    else if (key_is(it, "ng2.rate")) {
        s_present_rate = s_rate_saved = clampi(v, 0, 1000);
        s_extras.present_rate = (unsigned)s_present_rate;
        s_prepared = -1;
    }
    else if (key_is(it, "ng2.glide")) s_glide = s_glide_saved = v != 0;
    else if (key_is(it, "ng2.thread")) s_thread = s_thread_saved = v != 0;
    else if (key_is(it, "ng2.ease")) s_ease = s_ease_saved = clampi(v, 0, 2);
    else if (key_is(it, "ng2.shake")) { s_shake = s_shake_saved = v != 0; s_prepared = -1; }
    else if (key_is(it, "ng2.order")) { s_order = s_order_saved = clampi(v, 0, 1); s_prepared = -1; }
    else if (key_is(it, "ng2.soft")) s_soft = s_soft_saved = clampi(v, 0, 100);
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
    if (key_is(it, "ng2.soft")) return s_present_rate > 60;
    if (key_is(it, "ng2.glide") || key_is(it, "ng2.thread") || key_is(it, "ng2.ease")) return s_present_rate > 60;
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
    .present_layers  = present_layers,
    .present_phase   = present_phase,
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
