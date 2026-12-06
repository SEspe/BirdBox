#pragma once
/* Since-boot and per-day statistics (1.5.43).
 *
 * Two kinds of number are tracked, both published to Home Assistant and shown on
 * the Debug tab:
 *   - maxima / minima: the worst value since boot and the worst value today, for
 *     the per-event timings and the free-heap low-water mark;
 *   - day totals: today's share of a since-boot counter (the counter itself keeps
 *     running and is still served by /api/status).
 *
 * "Today" is the local calendar day. Before SNTP sets the clock the day key is
 * empty, and values recorded then are carried into the first real day rather than
 * filed under 1970. Day state lives in RAM, so it restarts at boot, like the other
 * live counters. Each maximum slot has one writer task, so no lock is needed. */

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    DS_GRAB_MS = 0,     /* motion frame grab (camera_grab wait)          */
    DS_DECODE_MS,       /* motion frame decode to 1/8 grey               */
    DS_LOOP_MS,         /* gap between detect-loop iterations            */
    DS_CAPTURE_MS,      /* capture_event(): inline save of an event      */
    DS_SUBMIT_MS,       /* capture hand-off to the classifier            */
    DS_QUEUE_PEAK,      /* classification queue depth                    */
    DS_HEAP_FREE,       /* free heap bytes, low-water (minimum) only     */
    DS_SLOT_COUNT
} dstat_id_t;

typedef enum {
    DT_WIFI_REC = 0,    /* WiFi disconnects                              */
    DT_EVENTS,          /* capture events                                */
    DT_TRIGGERS,        /* motion triggers                               */
    DT_CAM_RECOVERIES,  /* camera re-inits                               */
    DT_REJECTED,        /* oversized-cluster rejections                  */
    DT_CLS_DROPS,       /* classification queue drops                    */
    DT_TOTAL_COUNT
} dstat_total_t;

/* Raise a maximum slot. Ignored for DS_HEAP_FREE (use dstat_record_min). */
void     dstat_record_max(dstat_id_t id, int32_t v);
/* Lower the minimum slot, used for DS_HEAP_FREE. */
void     dstat_record_min(dstat_id_t id, int32_t v);
/* Since-boot and today's value. A slot with nothing recorded reads 0. */
void     dstat_get(dstat_id_t id, int32_t *since_boot, int32_t *today);

/* Today's part of a since-boot counter. `total` is the counter's current value.
 * The day starts counting from the value it had at the previous day change, or
 * from zero when the clock was not yet set at the previous change (so a boot
 * before SNTP keeps its count for the first real day). */
uint32_t dstat_total_today(dstat_total_t id, uint32_t total);

#ifdef __cplusplus
}
#endif
