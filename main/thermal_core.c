/* Chip temperature levels with hysteresis (FSD v3.85). See thermal_core.h. */
#include "thermal_core.h"

therm_level_t therm_next(therm_level_t prev, float celsius)
{
    if (celsius < -100.0f) return prev;                 /* sensor unavailable */
    if (celsius >= THERM_HOT_C) return THERM_HOT;
    if (prev == THERM_HOT && celsius >= THERM_RESUME_C) return THERM_HOT;
    if (prev == THERM_WARM && celsius >= THERM_WARM_RESUME_C) return THERM_WARM;
    if (celsius >= THERM_WARM_C) return THERM_WARM;
    return THERM_OK;
}
