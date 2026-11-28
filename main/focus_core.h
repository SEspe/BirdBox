#pragma once
/* Manual-focus aid: sharpness score for a grayscale region (FSD §5, v3.81).
 * Pure C, no ESP-IDF headers, unit-tested in test/host. */
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

typedef struct { int x0, y0, x1, y1; } focus_rect_t;   /* pixels, x1/y1 exclusive */

/* Clamp `r` into a w×h frame. Returns false if the result is smaller than
 * FOCUS_MIN_SIDE on either side (the caller then refuses the request). */
#define FOCUS_MIN_SIDE 16
bool focus_rect_clamp(focus_rect_t *r, int w, int h);

/* Per-mille (0..1000) box in the frame -> pixel rect, rounded. */
focus_rect_t focus_rect_from_permille(int x, int y, int w, int h, int fw, int fh);

/* Luma (BT.601 integer) from RGB888, n pixels. */
void focus_rgb_to_gray(const uint8_t *rgb, size_t n, uint8_t *gray);

/* Relative sharpness of a gw×gh gray buffer, 0..999. Gradient energy (squared
 * neighbour differences) over local contrast (squared deviation from the mean):
 * blur lowers the first and not the second, and a brightness or contrast change
 * cancels, so the number tracks focus rather than exposure. Compare values for
 * the SAME region within one run; they are not comparable across regions. */
uint32_t focus_score_gray(const uint8_t *g, int gw, int gh);
