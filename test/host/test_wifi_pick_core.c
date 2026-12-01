#include "test.h"
#include "wifi_pick_core.h"

void test_wifi_pick_core(void)
{
    int order[2];
    bool seen_both[2] = { true, true };
    bool seen_none[2] = { false, false };
    bool seen_alt[2]  = { false, true };

    /* Boot order: the stronger network first, even when it is the secondary.
     * This is the field case: primary at -79, secondary at -50. */
    int rssi[2] = { -79, -50 };
    CHECK_INT(wifi_pick_order(rssi, seen_both, 2, order), 2);
    CHECK_INT(order[0], 1);
    CHECK_INT(order[1], 0);

    /* Primary keeps the lead when it is within the 5 dB boot bonus. */
    rssi[0] = -55; rssi[1] = -58;               /* primary score -50 vs -58 */
    wifi_pick_order(rssi, seen_both, 2, order);
    CHECK_INT(order[0], 0);
    /* ...and loses once the secondary is more than the bonus stronger. */
    rssi[0] = -60; rssi[1] = -52;               /* -55 vs -52 */
    wifi_pick_order(rssi, seen_both, 2, order);
    CHECK_INT(order[0], 1);

    /* Only the secondary seen: it leads, the unseen primary follows, so the
     * failover walk still tries every stored network. */
    rssi[0] = 0; rssi[1] = -70;
    CHECK_INT(wifi_pick_order(rssi, seen_alt, 2, order), 2);
    CHECK_INT(order[0], 1);
    CHECK_INT(order[1], 0);

    /* Nothing seen: slot order, as before. */
    CHECK_INT(wifi_pick_order(rssi, seen_none, 2, order), 2);
    CHECK_INT(order[0], 0);
    CHECK_INT(order[1], 1);

    /* One network: a single entry. */
    CHECK_INT(wifi_pick_order(rssi, seen_both, 1, order), 1);
    CHECK_INT(order[0], 0);

    /* Smoothing: the first sample seeds the average (tenths of a dB). */
    CHECK_INT(wifi_pick_smooth(0, false, -60), -600);
    /* Then 30 % of the way towards each new sample.
     * -600 + 0.3 * (-800 - -600) = -660. */
    CHECK_INT(wifi_pick_smooth(-600, true, -80), -660);
    /* A single bad sample moves the average by only a fraction of the gap. */
    CHECK_INT(wifi_pick_smooth(-600, true, -40), -540);
    /* Converges on a steady value. */
    int32_t avg = -800;
    for (int i = 0; i < 20; i++) avg = wifi_pick_smooth(avg, true, -50);
    CHECK(avg >= -503 && avg <= -500);   /* integer EWMA stalls at -503 */

    /* Switch step: a 6 dB margin held on 2 consecutive checks. */
    wifi_pick_state_t st = { 0 };
    /* Candidate 6 dB ahead (exactly the margin) counts once. */
    CHECK_INT(wifi_pick_step(&st, -790, true, -730, 6, 2), WIFI_PICK_HOLD);
    CHECK_INT(st.confirms, 1);
    /* The second check in a row switches and clears the count. */
    CHECK_INT(wifi_pick_step(&st, -790, true, -730, 6, 2), WIFI_PICK_SWITCH);
    CHECK_INT(st.confirms, 0);

    /* One lucky check is not enough: the advantage disappears, count resets. */
    CHECK_INT(wifi_pick_step(&st, -790, true, -700, 6, 2), WIFI_PICK_HOLD);
    CHECK_INT(wifi_pick_step(&st, -790, true, -780, 6, 2), WIFI_PICK_HOLD);
    CHECK_INT(st.confirms, 0);
    CHECK_INT(wifi_pick_step(&st, -790, true, -700, 6, 2), WIFI_PICK_HOLD);

    /* Just short of the margin never counts. */
    st.confirms = 0;
    CHECK_INT(wifi_pick_step(&st, -790, true, -732, 6, 2), WIFI_PICK_HOLD);
    CHECK_INT(st.confirms, 0);

    /* An unseen candidate resets the count and never switches. */
    st.confirms = 1;
    CHECK_INT(wifi_pick_step(&st, -790, false, -500, 6, 2), WIFI_PICK_HOLD);
    CHECK_INT(st.confirms, 0);

    /* Return to the old network needs a wider margin: 10 dB, not 6. */
    CHECK_INT(wifi_pick_step(&st, -790, true, -730, 10, 2), WIFI_PICK_HOLD);
    CHECK_INT(st.confirms, 0);
    CHECK_INT(wifi_pick_step(&st, -790, true, -690, 10, 2), WIFI_PICK_HOLD);
    CHECK_INT(wifi_pick_step(&st, -790, true, -690, 10, 2), WIFI_PICK_SWITCH);

    /* Fast path: a failing current link (below -85 dBm) switches on the first
     * qualifying check. */
    st.confirms = 0;
    CHECK_INT(wifi_pick_step(&st, -880, true, -810, 6, 2), WIFI_PICK_SWITCH);
    CHECK_INT(st.confirms, 0);
    /* But the fast path still needs the margin: no switch to a worse AP. */
    CHECK_INT(wifi_pick_step(&st, -880, true, -870, 6, 2), WIFI_PICK_HOLD);
    /* A link at exactly the floor is not failing: confirmations apply. */
    st.confirms = 0;
    CHECK_INT(wifi_pick_step(&st, -850, true, -780, 6, 2), WIFI_PICK_HOLD);
    CHECK_INT(wifi_pick_step(&st, -850, true, -780, 6, 2), WIFI_PICK_SWITCH);
}
