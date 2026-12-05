#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* On-device species identification (FSD §3.2): quantized int8/uint8
 * classifier (TFLite-Micro + esp-nn) on the S3. Asynchronous — capture is
 * never delayed; the classifier task writes the visit-log row when the
 * label is ready. Top-3 + confidence; below threshold -> "Unidentified
 * bird"; "background" guard class -> "no bird". Disabled on ESP32-classic
 * and when no model file is present on SD (captures stay "unclassified"). */

esp_err_t classify_init(void);

/* False when disabled (no S3, no SD, no model file, or init failed) —
 * callers fall back to the pre-§3.2 "unclassified" visit-log path. */
bool classify_available(void);

typedef struct {
    char    top_label[3][64];   /* raw model labels, best first */
    uint8_t top_pct[3];         /* confidence 0-100 */
    char    species[64];        /* decision: English common name,
                                   "Unidentified bird" or "no bird" (threshold
                                   + guard applied) */
    char    latin[64];          /* scientific binomial; empty for the three
                                   sentinel values above (§3.2 language
                                   selection — species_i18n.h always shows
                                   this regardless of display language) */
    uint8_t confidence_pct;     /* top-1 confidence */
    int32_t duration_ms;        /* inference (Invoke) time */
} classify_result_t;

/* Normalized region-of-interest (0..1, origin top-left, source-frame axes)
 * that motion detection found changed — used to "zoom" species ID onto the
 * bird (FSD §3.1/§3.2). An empty rect (x1<=x0 || y1<=y0) means "whole frame":
 * the classifier center-crops as before. */
typedef struct { float x0, y0, x1, y1; } roi_t;
static inline bool  roi_is_empty(roi_t r) { return r.x1 <= r.x0 || r.y1 <= r.y0; }
static inline roi_t roi_none(void) { roi_t r = {0, 0, 0, 0}; return r; }

/* Frame capacity per event: how many of an event's saved frames the classifier
 * carries and scores. Sized to the max capture_count (settings.c clamps ccnt to
 * 10), so EVERY captured frame is classified — not just the first few (§3.2).
 * The iNat tier scores all of them and requires the winning species to be
 * corroborated by >=2 frames (v2.26); the nordic tier keeps its best-of-N +
 * evidence-pooling over the same set. The event's first frame is often the
 * worst (bird mid-entry / motion-blurred), so scoring all and cross-checking
 * beats trusting any single view. */
#define CLASSIFY_BEST_OF_N 14   /* up to 10 slow (capture_count clamp) + 4 fast (v2.56) */

/* Fast-burst backup (v2.56): FAST_BURST_N frames ~FAST_BURST_MS apart, grabbed
 * right at the trigger to catch a fast, short-visit bird the 1 s slow cadence
 * misses. Captured on every event but SCORED only if the slow frames fail to
 * classify (classify.cpp pools them in then). */
#define FAST_BURST_N   4
#define FAST_BURST_MS  0     /* 0 = grab the fast frames back-to-back, as fast as the
                                sensor allows (v2.60). At HD the ~740 ms grab+save
                                already dwarfs any small delay, so an added wait only
                                slowed the burst; the real floor is the OV2640 frame
                                rate at 20 MHz XCLK. The Debug panel shows the measured
                                average gap so the actual speed is visible. */

/* Queues a visit event for async best-of-N classification + visit-log write.
 * `paths` are the event's saved-frame paths (web-relative, e.g.
 * "/captures/DAY/NAME.jpg"), best-first; up to CLASSIFY_BEST_OF_N (= the max
 * capture_count, i.e. all of them) are scored. The classifier re-reads each
 * from SD. `rois` is the
 * parallel array of per-frame motion regions — species ID zooms each frame
 * onto its own ROI (empty rect -> whole frame; honoured only when
 * g_settings.detect_zoom is on). All args are copied; the caller keeps
 * ownership. Returns false (classifier disabled or queue full) so the caller
 * can write the fallback "unclassified" row. */
bool classify_submit_event(const char (*paths)[96], const roi_t *rois,
                           int path_count, int fast_count, const char *ts,
                           int frames, const char *first_path);

/* Synchronous one-shot classification (POST /api/classify). Blocks the
 * caller for the full decode + inference (~seconds); shares a lock with
 * the event task. */
esp_err_t classify_run_sync(const uint8_t *jpeg, size_t len,
                            classify_result_t *out);

/* Decode `jpeg`, crop a square centred on `roi` (padded ~1.4x) at native decode
 * resolution and re-encode JPEG into *out_jpg (caller frees). For feeding the
 * online iNat tier a subject-filling, still-sharp crop of a small/off-centre
 * bird. Returns ESP_ERR_INVALID_ARG for an empty ROI. (v2.30) */
esp_err_t classify_crop_jpeg(const uint8_t *jpeg, size_t len, roi_t roi,
                             uint8_t **out_jpg, size_t *out_len);

/* Re-check one day (FSD §3.4): re-runs species ID over every visit-log row
 * of `date` ("YYYY-MM-DD") with the current model/settings, rewriting each
 * row in place as it completes (timestamp/frames/first_frame are preserved;
 * species/confidence/latin/roi/top3 are replaced; user-corrected rows are
 * skipped). Asynchronous — runs in its own task, one recheck at a time.
 * `files` optionally narrows the run to rows whose first_frame basename is
 * in the comma-separated list (NULL/empty = the whole day) — the Gallery's
 * recheck-selected, since a full day takes ~5-10 s per row. Returns false
 * when the classifier is unavailable, no SD, or a recheck is already
 * running; a date with no (matching) rows finishes immediately (total 0). */
bool classify_recheck_start(const char *date, const char *files);

/* Progress of the current (busy=true) or most recent recheck. `date` may be
 * NULL; done/total are 0 before the row scan finishes. */
void classify_recheck_status(bool *busy, int *done, int *total,
                             char *date, size_t date_len);

/* Debug-card data (FSD §5) */
/* How long reading one saved frame back off the card took, and the worst since
 * boot. Part of the classification time that is ours, not the remote service. */
/* Frames actually uploaded for the last event. Since scoring stops as soon as
 * the verdict is decided, this is normally well below the number saved - and it
 * is the honest denominator for the classification time. */
int32_t     classify_last_uploads(void);

/* iNat calls for the last event. NOT the same as frames: a frame the whole
 * image cannot identify costs a second call for its crop when detect_zoom is
 * on, so this can be up to twice classify_last_uploads(). This is the number
 * that explains the time. */
int32_t     classify_last_calls(void);

/* Today's iNaturalist counters (1.5.40): calls, uploads, live events and the
 * events that were declined. `day` is YYYY-MM-DD, or empty before SNTP. */
void        classify_inat_daily(char *day, size_t dlen, uint32_t *calls,
                                uint32_t *uploads, uint32_t *events, uint32_t *declined);

int32_t     classify_sd_read_ms(void);
int32_t     classify_sd_read_max_ms(void);

int32_t     classify_last_duration_ms(void);   /* wall ms of the last event's
                                                  whole tier cascade (v2.71);
                                                  -1 = none yet */
const char *classify_model_name(void);         /* "" when iNat CV is disabled */
int         classify_label_count(void);        /* target_species.h vocabulary
                                                  (relabel picker + cloud
                                                  prompt), NOT model labels */
const char *classify_last_species(void);       /* last event decision, "" */
const char *classify_last_latin(void);         /* matching binomial, "" */
/* Classification backlog (v3.18). Depth is what an event waits behind; peak is
 * the high-water mark since boot, because a 60 s poll cannot see a burst that
 * fills and drains between samples; drops counts events lost to a full queue
 * for 15 s, which previously only reached the serial log. */
uint16_t    classify_queue_depth(void);
uint16_t    classify_queue_max(void);
uint16_t    classify_queue_peak(void);
uint32_t    classify_queue_drops(void);

bool        classify_busy(void);               /* an event is being scored right now (queue
                                                  non-empty or a job in flight) — drives the
                                                  live view's CLASSIFYING state (v2.54) */
bool        classify_fastfallback_active(void); /* true while the fast-burst backup frames are
                                                  being scored because the slow frames failed —
                                                  drives the live view's FASTBIRD state (v2.56) */
const char *classify_last_file(void);          /* web-relative path of the frame that
                                                  scored the last ID's peak confidence —
                                                  the "best image" of that event; "" if
                                                  nothing has been identified (v2.53) */
uint8_t     classify_last_confidence(void);    /* confidence % of last event */
bool        classify_last_event_identified(void); /* did the most recent event get a real
                                                     species? false ⇒ clear the live badge */
uint32_t    classify_result_seq(void);         /* ++ each time an async classification result
                                                  lands; the live "Current" badge keys on it */
/* The most recent VISIT's outcome — "unclassified" (conf 0) when nothing was
 * identified; "no bird" events are not visits and leave it alone. Copies the
 * strings out (another task writes them) and returns a sequence that moves once
 * per visit logged since boot, 0 = none yet. */
uint32_t    classify_last_visit(char *species, size_t sp_len,
                                char *latin, size_t lat_len, uint8_t *conf);

/* Vocabulary access for the relabel picker (FSD §3.4/v1.51): entry at index i
 * ("Latin (Common)"), "" out of range; and whether it is in the Norway subset.
 * The source is target_species.h — there have been no model labels since the
 * 0.74.0 iNat-only pivot, so every entry is in-region and the second call is
 * kept only so the picker's filter has something to ask. */
const char *classify_label(int i);
bool        classify_label_region(int i);

#ifdef __cplusplus
}
#endif
