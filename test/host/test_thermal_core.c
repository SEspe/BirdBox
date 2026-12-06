#include "test.h"
#include "thermal_core.h"

void test_thermal_core(void)
{
    /* Steady climb: OK -> WARM at 75 -> HOT at 80. */
    therm_level_t l = THERM_OK;
    l = therm_next(l, 74.9f); CHECK_INT(l, THERM_OK);
    l = therm_next(l, 75.0f); CHECK_INT(l, THERM_WARM);
    l = therm_next(l, 79.9f); CHECK_INT(l, THERM_WARM);
    l = therm_next(l, 80.0f); CHECK_INT(l, THERM_HOT);

    /* Hysteresis: HOT holds until the reading falls below 77, not at 79.9. */
    l = therm_next(l, 79.9f); CHECK_INT(l, THERM_HOT);
    l = therm_next(l, 78.0f); CHECK_INT(l, THERM_HOT);
    l = therm_next(l, 77.0f); CHECK_INT(l, THERM_HOT);   /* 77 itself still HOT */
    l = therm_next(l, 76.9f); CHECK_INT(l, THERM_WARM);  /* drops to WARM, not OK */

    /* WARM holds until the reading falls below 73, so it does not flicker at 75. */
    l = therm_next(l, 74.0f); CHECK_INT(l, THERM_WARM);
    l = therm_next(l, 73.0f); CHECK_INT(l, THERM_WARM);  /* 73 itself still WARM */
    l = therm_next(l, 72.9f); CHECK_INT(l, THERM_OK);
    /* From OK, 74 is not WARM: WARM needs 75 from below. */
    CHECK_INT(therm_next(THERM_OK, 74.0f), THERM_OK);

    /* A WARM reading does not make HOT: HOT needs 80 from below. */
    l = therm_next(THERM_OK, 78.0f); CHECK_INT(l, THERM_WARM);

    /* A HOT chip that cools below 73 steps down to OK, not stuck at WARM. */
    CHECK_INT(therm_next(THERM_HOT, 72.0f), THERM_OK);

    /* Sensor unavailable (-1000 sentinel) keeps the previous level. */
    CHECK_INT(therm_next(THERM_HOT, -1000.0f), THERM_HOT);
    CHECK_INT(therm_next(THERM_OK, -1000.0f), THERM_OK);
}
