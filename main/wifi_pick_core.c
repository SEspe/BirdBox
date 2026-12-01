#include "wifi_pick_core.h"

int wifi_pick_order(const int rssi[], const bool seen[], int n, int order[])
{
    /* Score: seen networks by RSSI, slot 0 with the boot bonus. Selection sort
     * keeps this dependency-free and is fine for two entries. */
    int used[8] = {0};
    int out = 0;
    if (n > 8) n = 8;
    for (;;) {
        int best = -1, best_score = 0;
        for (int i = 0; i < n; i++) {
            if (used[i] || !seen[i]) continue;
            int score = rssi[i] + (i == 0 ? WIFI_PICK_BOOT_BONUS_DB : 0);
            if (best < 0 || score > best_score) { best = i; best_score = score; }
        }
        if (best < 0) break;
        used[best] = 1;
        order[out++] = best;
    }
    for (int i = 0; i < n; i++)          /* unseen networks, slot order */
        if (!used[i]) order[out++] = i;
    return out;
}

int32_t wifi_pick_smooth(int32_t avg_x10, bool have_avg, int rssi)
{
    int32_t sample_x10 = (int32_t) rssi * 10;
    if (!have_avg) return sample_x10;
    /* Integer EWMA: new = old + alpha * (sample - old). Division truncates
     * toward zero, which is harmless at tenths of a dB. */
    return avg_x10 + ((sample_x10 - avg_x10) * WIFI_PICK_EWMA_NEW_PCT) / 100;
}

wifi_pick_action_t wifi_pick_step(wifi_pick_state_t *st, int32_t cur_x10,
                                  bool other_seen, int32_t other_x10,
                                  int margin_db, int confirms_needed)
{
    if (!other_seen) { st->confirms = 0; return WIFI_PICK_HOLD; }

    int32_t need_x10 = cur_x10 + (int32_t) margin_db * 10;
    if (other_x10 < need_x10) { st->confirms = 0; return WIFI_PICK_HOLD; }

    /* A failing current link needs no confirmation: waiting here only keeps
     * a dead connection in place. */
    bool failing = cur_x10 < (int32_t) WIFI_PICK_FLOOR_DBM * 10;
    if (failing || ++st->confirms >= confirms_needed) {
        st->confirms = 0;
        return WIFI_PICK_SWITCH;
    }
    return WIFI_PICK_HOLD;
}
