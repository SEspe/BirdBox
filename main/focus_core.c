/* Manual-focus aid: pure logic, see focus_core.h. */
#include "focus_core.h"
#include <stdbool.h>

bool focus_rect_clamp(focus_rect_t *r, int w, int h)
{
    if (!r || w <= 0 || h <= 0) return false;
    if (r->x0 < 0) r->x0 = 0;
    if (r->y0 < 0) r->y0 = 0;
    if (r->x1 > w) r->x1 = w;
    if (r->y1 > h) r->y1 = h;
    return (r->x1 - r->x0) >= FOCUS_MIN_SIDE && (r->y1 - r->y0) >= FOCUS_MIN_SIDE;
}

focus_rect_t focus_rect_from_permille(int x, int y, int w, int h, int fw, int fh)
{
    focus_rect_t r;
    r.x0 = (int) (((long) x * fw + 500) / 1000);
    r.y0 = (int) (((long) y * fh + 500) / 1000);
    r.x1 = (int) (((long) (x + w) * fw + 500) / 1000);
    r.y1 = (int) (((long) (y + h) * fh + 500) / 1000);
    return r;
}

void focus_rgb_to_gray(const uint8_t *rgb, size_t n, uint8_t *gray)
{
    for (size_t i = 0; i < n; i++) {
        const uint8_t *p = rgb + 3 * i;
        gray[i] = (uint8_t) ((77u * p[0] + 150u * p[1] + 29u * p[2]) >> 8);
    }
}

uint32_t focus_score_gray(const uint8_t *g, int gw, int gh)
{
    if (!g || gw < 2 || gh < 2) return 0;

    /* Mean, then gradient energy and deviation energy in integers. */
    int64_t sum = 0;
    size_t  n = (size_t) gw * gh;
    for (size_t i = 0; i < n; i++) sum += g[i];
    int64_t mean = sum / (int64_t) n;

    int64_t grad = 0, dev = 0;
    for (int y = 0; y < gh; y++) {
        for (int x = 0; x < gw; x++) {
            int64_t v = g[(size_t) y * gw + x];
            int64_t d = v - mean;
            dev += d * d;
            if (x + 1 < gw) { int64_t e = g[(size_t) y * gw + x + 1] - v; grad += e * e; }
            if (y + 1 < gh) { int64_t e = g[(size_t) (y + 1) * gw + x] - v; grad += e * e; }
        }
    }
    if (dev <= 0) return 0;            /* flat region: nothing to focus on */

    /* Both sums are over ~2n (grad) and n (dev) terms, so scale dev by 2 to keep
     * the ratio near 1 for a sharp, fully-textured region. */
    int64_t score = (grad * 1000) / (dev * 2 + 1);
    if (score > 999) score = 999;
    return (uint32_t) score;
}
