#pragma once
/* Network choice for the two stored WiFi networks (FSD §4.7, v3.87). Pure C,
 * no ESP-IDF headers, unit-tested in test/host.
 *
 * Three decisions:
 *   - boot order: the strongest stored network first, not slot order;
 *   - a smoothed RSSI per network, so one noisy scan cannot decide;
 *   - a switch step with a margin, a confirmation count, and a fast path for a
 *     link that is actually failing. The caller owns the cooldown and the
 *     streaming/OTA guards. */

#include <stdbool.h>
#include <stdint.h>

#define WIFI_PICK_BOOT_BONUS_DB     5     /* primary favoured at boot         */
#define WIFI_PICK_FLOOR_DBM       (-85)   /* below this the link is failing   */
#define WIFI_PICK_EWMA_NEW_PCT      30    /* weight of a new sample, percent  */

/* Boot order over n stored networks (n <= 2 in practice). rssi[i] is the best
 * RSSI seen for network i, seen[i] says whether it was seen at all. Writes the
 * indices into order[] — seen networks strongest first (slot 0 gets the boot
 * bonus), then unseen ones in slot order, so the existing failover walk still
 * tries every stored network. Returns n. */
int wifi_pick_order(const int rssi[], const bool seen[], int n, int order[]);

/* One EWMA step in tenths of a dB. have_avg false seeds the average with the
 * sample. */
int32_t wifi_pick_smooth(int32_t avg_x10, bool have_avg, int rssi);

typedef struct { int confirms; } wifi_pick_state_t;

typedef enum {
    WIFI_PICK_HOLD   = 0,
    WIFI_PICK_SWITCH = 1
} wifi_pick_action_t;

/* One preference check. cur_x10 and other_x10 are smoothed RSSI in tenths of
 * a dB. The candidate must beat the current network by margin_db on
 * confirms_needed checks in a row. If the current link is below the failure
 * floor, one qualifying check is enough. An unseen candidate resets the
 * count. */
wifi_pick_action_t wifi_pick_step(wifi_pick_state_t *st, int32_t cur_x10,
                                  bool other_seen, int32_t other_x10,
                                  int margin_db, int confirms_needed);
