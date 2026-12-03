#pragma once
/* Chip temperature levels with hysteresis (FSD §5, v3.85). Pure C, no ESP-IDF
 * headers, unit-tested in test/host.
 *
 * The Live stream is refused while the chip is HOT and resumes only once it
 * cools below THERM_RESUME_C, so the stream does not switch on and off around a
 * single threshold. */

typedef enum {
    THERM_OK = 0,   /* below THERM_WARM_C */
    THERM_WARM = 1, /* THERM_WARM_C and up, below THERM_HOT_C; stays WARM until below THERM_WARM_RESUME_C */
    THERM_HOT = 2   /* THERM_HOT_C and up; stays HOT until below THERM_RESUME_C */
} therm_level_t;

#define THERM_WARM_C         70.0f
#define THERM_WARM_RESUME_C  68.0f
#define THERM_HOT_C          80.0f
#define THERM_RESUME_C       75.0f

/* Next level from the previous one and a new reading in °C. A reading below
 * -100 (sensor unavailable) keeps the previous level rather than clearing a HOT
 * state on a bad read. */
therm_level_t therm_next(therm_level_t prev, float celsius);
