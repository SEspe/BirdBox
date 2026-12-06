/* Since-boot and per-day statistics (1.5.43). See daystat.h.
 *
 * Pure logic on top of the local clock. Nothing here touches the hardware, so the
 * day-roll rules can be exercised on a PC by swapping dstat_today(). */

#include "daystat.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#define DAY_KEY_LEN 12        /* "YYYY-MM-DD" + NUL */

/* A max slot starts at 0 and only rises; the min slot starts at INT32_MAX and only
 * falls, and reads as 0 until something is recorded. */
typedef struct {
    int32_t boot;             /* since boot                                  */
    int32_t day;              /* today                                       */
    char    key[DAY_KEY_LEN]; /* the day `day` belongs to; "" before SNTP   */
} slot_t;

typedef struct {
    uint32_t base;            /* counter value at the start of the day        */
    char     key[DAY_KEY_LEN];
} total_t;

static slot_t s_slot[DS_SLOT_COUNT] = {
    [DS_HEAP_FREE] = { INT32_MAX, INT32_MAX, "" },
};
static total_t s_total[DT_TOTAL_COUNT];

/* The local day as YYYY-MM-DD, or "" while the clock is still ~1970. */
static void dstat_today(char *out, size_t n)
{
    time_t now = time(NULL);
    struct tm tmv;
    localtime_r(&now, &tmv);
    if (tmv.tm_year + 1900 < 2020) {
        out[0] = '\0';
        return;
    }
    strftime(out, n, "%Y-%m-%d", &tmv);
}

/* Start a new day for a slot. Moving out of the pre-SNTP bucket keeps the value
 * already recorded, so a boot before the clock is set still counts for the day. */
static void roll_slot(slot_t *s, const char *today, int32_t reset_value)
{
    if (strcmp(s->key, today) == 0) return;
    if (s->key[0] != '\0') s->day = reset_value;
    snprintf(s->key, sizeof(s->key), "%s", today);
}

void dstat_record_max(dstat_id_t id, int32_t v)
{
    if (id >= DS_SLOT_COUNT || id == DS_HEAP_FREE) return;
    char today[DAY_KEY_LEN];
    dstat_today(today, sizeof(today));
    slot_t *s = &s_slot[id];
    roll_slot(s, today, 0);
    if (v > s->boot) s->boot = v;
    if (v > s->day)  s->day  = v;
}

void dstat_record_min(dstat_id_t id, int32_t v)
{
    if (id != DS_HEAP_FREE) return;
    char today[DAY_KEY_LEN];
    dstat_today(today, sizeof(today));
    slot_t *s = &s_slot[id];
    roll_slot(s, today, INT32_MAX);
    if (v < s->boot) s->boot = v;
    if (v < s->day)  s->day  = v;
}

void dstat_get(dstat_id_t id, int32_t *since_boot, int32_t *today_value)
{
    int32_t b = 0, d = 0;
    if (id < DS_SLOT_COUNT) {
        char today[DAY_KEY_LEN];
        dstat_today(today, sizeof(today));
        slot_t *s = &s_slot[id];
        roll_slot(s, today, id == DS_HEAP_FREE ? INT32_MAX : 0);
        b = s->boot;
        d = s->day;
        /* A minimum with nothing recorded yet is INT32_MAX; report 0 instead. */
        if (id == DS_HEAP_FREE) {
            if (b == INT32_MAX) b = 0;
            if (d == INT32_MAX) d = 0;
        }
    }
    if (since_boot) *since_boot = b;
    if (today_value) *today_value = d;
}

uint32_t dstat_total_today(dstat_total_t id, uint32_t total)
{
    if (id >= DT_TOTAL_COUNT) return total;
    char today[DAY_KEY_LEN];
    dstat_today(today, sizeof(today));
    total_t *t = &s_total[id];
    if (strcmp(t->key, today) != 0) {
        /* A real previous day starts from the current value; the pre-SNTP bucket
         * (or a fresh boot) starts from zero so the count since boot is kept. */
        t->base = (t->key[0] != '\0') ? total : 0;
        snprintf(t->key, sizeof(t->key), "%s", today);
    }
    /* The counter restarted (reboot) below the stored base: restart the base. */
    if (total < t->base) t->base = total;
    return total - t->base;
}
