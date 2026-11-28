#include "test.h"
#include "focus_core.h"
#include <string.h>

/* 64×16 buffer: left half 40, right half 200. `soft` blurs the step over `soft`
 * columns; soft = 1 is a hard edge. */
static void make_step(uint8_t *g, int w, int h, int base, int amp, int soft)
{
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            int lo = w / 2 - soft / 2;
            int v;
            if (x < lo) v = base;
            else if (x >= lo + soft) v = base + amp;
            else v = base + amp * (x - lo + 1) / (soft + 1);
            g[(size_t) y * w + x] = (uint8_t) v;
        }
}

void test_focus_core(void)
{
    enum { W = 64, H = 16 };
    static uint8_t sharp[W * H], blur[W * H], bright[W * H], flat[W * H];

    make_step(sharp, W, H, 40, 160, 1);
    make_step(blur,  W, H, 40, 160, 12);
    uint32_t s_sharp = focus_score_gray(sharp, W, H);
    uint32_t s_blur  = focus_score_gray(blur,  W, H);
    CHECK(s_sharp > s_blur);                       /* blur lowers the score */
    CHECK(s_blur > 0);
    CHECK(s_sharp <= 999);

    /* Brightness offset: differences unchanged, so the score is unchanged. */
    make_step(bright, W, H, 90, 160, 1);
    CHECK_INT(focus_score_gray(bright, W, H), s_sharp);

    /* Flat region has no detail to focus on. */
    memset(flat, 128, sizeof(flat));
    CHECK_INT(focus_score_gray(flat, W, H), 0);
    CHECK_INT(focus_score_gray(NULL, W, H), 0);
    CHECK_INT(focus_score_gray(sharp, 1, H), 0);

    /* Rect: per-mille maps to pixels, clamps, and refuses tiny boxes. */
    focus_rect_t r = focus_rect_from_permille(100, 200, 300, 400, 1280, 720);
    CHECK_INT(r.x0, 128); CHECK_INT(r.y0, 144);
    CHECK_INT(r.x1, 512); CHECK_INT(r.y1, 432);
    focus_rect_t far = { -50, 700, 5000, 900 };
    CHECK(focus_rect_clamp(&far, 1280, 720));
    CHECK_INT(far.x0, 0); CHECK_INT(far.x1, 1280);
    CHECK_INT(far.y1, 720);
    focus_rect_t tiny = { 10, 10, 20, 20 };
    CHECK(!focus_rect_clamp(&tiny, 1280, 720));

    /* RGB to luma: white stays white, black stays black, green is brightest. */
    uint8_t rgb[9] = { 255,255,255,  0,0,0,  0,255,0 }, gr[3];
    focus_rgb_to_gray(rgb, 3, gr);
    CHECK_INT(gr[0], 255); CHECK_INT(gr[1], 0);
    CHECK(gr[2] > 120 && gr[2] < 160);
}
