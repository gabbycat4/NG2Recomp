/* layer_harness.c - checks src/ng2_extras.c's GPU layers against draw_smooth
 * (the CPU picture) on recorded play, without a window.
 *   gcc -std=c11 -O2 -w -I nesrecomp/runner/cyc -I nesrecomp/runner -I recomp-ui/src -I src \
 *       tools/layer_harness.c -o ~/lh -lm
 *   ~/lh SEG.scroll SEG.oam [SEG.ppu] [ease]       (one segment)
 * SEG.* from tools/segment_logs.py (build-play/diagnostics/measure/).
 * Per frame: the scroll bands (every band's X and Y, the train's layers too)
 * and OAM come from the logs; the background and the sprite graphics are made
 * up (a different colour per scrolled position / CHR byte, some background
 * pixels transparent, a few sprites behind the background), so every
 * misplaced pixel shows. 8x16 sprites if the .ppu log says so. Then, at 240
 * pictures a second, all 4 pictures of every frame: the layers composed as
 * the graphics card draws them (ly_compose_cpu) vs draw_smooth.
 * Prints: pictures compared, pictures that differ, pixels that differ, and
 * the first few frames with differences. */
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "cyc_host_extras.h"
#include "cyc_core.h"
#include "cyc_render.h"

enum { HB_MAX = 32 };
static uint8_t H_oam[256];
static int H_nb, H_start[HB_MAX], H_x[HB_MAX], H_y[HB_MAX], H_on[HB_MAX];
static bool H_tall;
static long H_frame;

static int hband(int y) { int b = 0; for (int i = 0; i < H_nb; ++i) if (H_start[i] <= y) b = i; return b; }
static uint32_t hash(uint32_t v) { v ^= v >> 16; v *= 0x7feb352d; v ^= v >> 15; v *= 0x846ca68b; v ^= v >> 16; return v; }

const uint8_t *cyc_render_oam(void) { return H_oam; }
uint8_t cyc_render_line_mask(int y) { return H_on[hband(y)] ? 0x1e : 0x16; }
bool cyc_render_line_sprite16(int y) { (void)y; return H_tall; }
uint16_t cyc_render_line_sprite_table(int y) { (void)y; return 0; }
uint16_t cyc_render_line_bg_table(int y) { (void)y; return 0x1000; }
int cyc_render_line_scroll_x(int y) { return H_x[hband(y)]; }
int cyc_render_line_scroll_y(int y) { int b = hband(y); return (H_y[b] + (y - H_start[b])) % 480; }
uint8_t cyc_render_chr(uint16_t a) { return (uint8_t)hash(a * 2654435761u); }
uint32_t cyc_render_color(int i) { return hash((uint32_t)i + 77) & 0xFFFFFF; }
uint8_t cyc_render_palette(int e) { (void)e; return 0; }
void cyc_render_capture_background(bool e) { (void)e; }
static uint8_t H_bgop[256 * 240];
bool cyc_render_background(uint32_t *o)
{
    for (int y = 0; y < 240; ++y) {
        int b = hband(y), sx = H_x[b], sy = (H_y[b] + (y - H_start[b])) % 480;
        for (int x = 0; x < 256; ++x) {
            uint32_t h = hash((uint32_t)(((sx + x) & 511) | (sy << 9)) * 31u + (uint32_t)b * 7919u);
            o[y * 256 + x] = H_on[b] ? h & 0xFFFFFF : 0;
            H_bgop[y * 256 + x] = H_on[b] && (h >> 24) > 60;
        }
    }
    return true;
}
const uint8_t *cyc_frame_bg_opaque(void) { return H_bgop; }
static uint32_t H_pic[256 * 240];
const uint32_t *cyc_render_present(int *w, int *h) { *w = 256; *h = 240; return H_pic; }

#include "ng2_extras.c"

int main(int argc, char **argv)
{
    if (argc < 3) { fprintf(stderr, "usage: lh SEG.scroll SEG.oam [SEG.ppu] [ease]\n"); return 2; }
    FILE *fs = fopen(argv[1], "r"), *fo = fopen(argv[2], "r"), *fp = argc > 3 ? fopen(argv[3], "r") : NULL;
    if (!fs || !fo) { perror("open"); return 1; }
    if (argc > 4) s_ease = atoi(argv[4]);
    char ls[4096], lo[4096], lp[8192];
    if (fp) while (fgets(lp, sizeof lp, fp)) if (lp[0] != '#') { char *q = strstr(lp, " 0:"); H_tall = q && q[5] == 'T'; break; }
    s_present_rate = 240;
    s_extras.present_rate = 240;
    if (getenv("LH_NOGLIDE")) s_glide = 0;
    long pics = 0, badpics = 0, badpx = 0, frames = 0, shown = 0;
    long sf = -1;
    while (fgets(lo, sizeof lo, fo)) {
        if (lo[0] == '#') continue;
        char *p = lo;
        long f = strtol(p, &p, 10);
        for (int i = 0; i < 64; ++i) {
            unsigned v = (unsigned)strtoul(p, &p, 16);
            H_oam[i * 4] = v >> 24; H_oam[i * 4 + 1] = (v >> 16) & 255; H_oam[i * 4 + 2] = (v >> 8) & 255; H_oam[i * 4 + 3] = v & 255;
        }
        /* a few sprites behind the background (made up: slots whose tile is a multiple of 7) */
        if (!getenv("LH_NOBEHIND")) for (int i = 0; i < 64; ++i) if (H_oam[i * 4 + 1] % 7 == 0) H_oam[i * 4 + 2] |= 0x20;
        if (getenv("LH_NOSPR")) for (int i = 0; i < 64; ++i) H_oam[i * 4] = 0xF8;
        bool got = false;
        while (sf < f && fgets(ls, sizeof ls, fs)) {
            if (ls[0] == '#') { if (strstr(ls, "state loaded") || strstr(ls, "power on")) state_loaded(NULL); continue; }
            char *q = ls;
            sf = strtol(q, &q, 10);
            strtol(q, &q, 10); strtol(q, &q, 10);
            int nb = (int)strtol(q, &q, 10);
            if (sf != f) continue;
            H_nb = 0;
            for (int i = 0; i < nb && H_nb < HB_MAX; ++i) {
                while (*q == ' ') ++q;
                int st, x, y;
                if (sscanf(q, "%d:%d,%d", &st, &x, &y) == 3) { H_start[H_nb] = st; H_x[H_nb] = x; H_y[H_nb] = y; H_on[H_nb++] = 1; }
                else if (sscanf(q, "%d:off", &st) == 1) { H_start[H_nb] = st; H_x[H_nb] = H_y[H_nb] = 0; H_on[H_nb++] = 0; }
                else break;
                while (*q && *q != ' ') ++q;
            }
            got = H_nb > 0;
        }
        if (!got) continue;
        H_frame = f;
        ++frames;
        frame_end(NULL);
        if (getenv("LH_POSE")) {   /* enemies (palette 1-3): own glide = drawn spot - the game's spot on the eased scenery */
            static long n, far4, far2, far_slow; static double mx;
            for (int i = 0; i < 64; ++i) { const uint8_t *o = cyc_render_oam() + i * 4; if (o[0] >= 0xEF || !(o[2] & 3) || hud_icon(o)) continue;
                for (int ph = 0; ph < 4; ++ph) { double gx, gy; sprite_glide_offset(i, ph * 0.25, &gx, &gy);
                    double ox = s_gl_ok[i] ? gx - band_offset(s_cam_band, ph * 0.25) : 0, d = fmax(fabs(ox), fabs(gy));
                    ++n; far2 += d > 2; far4 += d > 4; if (d > mx) mx = d;
                    if (d > 4) { double sp = fmax(s_gm[i].valid ? fabs(motion_speed(&s_gm[i])) : 0, s_gmy[i].valid ? fabs(motion_speed(&s_gmy[i])) : 0);
                        static long slow; slow += sp < 2.5; if (getenv("LH_POSE")[0] == 'v' && sp < 2.5) printf("  slow far f%ld ph%d t%02x a%02x x%d y%d off %.2f,%.2f speed %.2f\n", f, ph, o[1], o[2], o[3], o[0], ox, gy, sp);
                        if (ph == 3 && i == 63) {} printf(""); far_slow = slow; } } }
            printf("P %ld %ld %ld %.2f slow %ld\n", n, far2, far4, mx, far_slow); continue; }
        if (getenv("LH_ICON")) { static double mx; static long ni; for (int sl = 0; sl < 64; ++sl) { const uint8_t *o = cyc_render_oam() + sl * 4; if (o[0] != 23 || (o[3] != 104 && o[3] != 112)) continue;
                for (int ph = 0; ph < 4; ++ph) { double gx, gy; sprite_glide_offset(sl, ph * 0.25, &gx, &gy); if (fabs(gx) > mx) mx = fabs(gx); if (fabs(gy) > mx) mx = fabs(gy); ++ni; } }
            if (getenv("LH_ICON")[0] == 'p') printf("I %ld %.3f\n", ni, mx); continue; }
        if (getenv("LH_SOFT")) { printf("S %ld %.3f %.3f %d\n", f, s_cam_band >= 0 ? s_bm[s_cam_band].v : 0.0, s_soft_cur, s_soft_top_line); continue; }
        if (s_prepared != s_frame) prepare();
        int ow = (NES_W - s_crop.left - s_crop.right) * s_scale, oh = (NES_H - s_crop.top - s_crop.bottom) * s_scale;
        for (int ph = 0; ph < 4; ++ph) {
            present_phase(NULL, ph * 0.25);
            CycLayer L[CYC_MAX_LAYERS];
            int w, h, n = present_layers(NULL, L, CYC_MAX_LAYERS, &w, &h);
            if (n <= 0) continue;
            if (!s_ly_smooth) continue;           /* one native layer: the same picture as present() */
            ++pics;
            draw_smooth(s_big, ow, oh, s_scale, s_crop);
            ly_compose_cpu(L, n, s_ck_gpu, ow, oh);
            long bad = 0;
            for (size_t i = 0; i < (size_t)ow * (size_t)oh; ++i) bad += (s_big[i] & 0xFFFFFFu) != (s_ck_gpu[i] & 0xFFFFFFu);
            if (bad && getenv("LH_DUMP") && badpics == atoi(getenv("LH_DUMP"))) {
                ppm_write("lh-cpu.ppm", s_big, ow, oh); ppm_write("lh-gpu.ppm", s_ck_gpu, ow, oh);
                for (int i = 0; i < s_nslots; ++i) { const uint8_t *o = s_snap_oam + s_slots[i] * 4; double gx, gy; sprite_glide_offset(s_slots[i], ph * 0.25, &gx, &gy);
                    printf("    slot %2d y %3d tile %02x attr %02x x %3d  group %2d  off %.3f,%.3f  ok %d\n", s_slots[i], o[0], o[1], o[2], o[3], s_ly_ig[i], gx, gy, s_gl_ok[s_slots[i]]); }
                for (int j = 0; j < s_nband; ++j) printf("    band %d start %d off %.3f\n", j, s_band[j].start, band_offset(j, ph * 0.25));
            }
            if (bad) { ++badpics; badpx += bad; if (shown++ < 5) printf("  frame %ld phase %.2f: %ld px differ (layers %d groups %d behind %d runs %d)\n", f, ph * 0.25, bad, n, s_ly_ng, s_ly_nbehind, s_ly_nrun); }
        }
    }
    printf("%s: frames %ld, smooth pictures compared %ld, differing %ld, pixels %ld\n", argv[1], frames, pics, badpics, badpx);
    return 0;
}
