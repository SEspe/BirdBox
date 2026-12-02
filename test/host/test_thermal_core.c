#include "test.h"
#include "thermal_core.h"

void test_thermal_core(void)
{
    /* Steady climb: OK -> WARM at 70 -> HOT at 80. */
    therm_level_t l = THERM_OK;
    l = therm_next(l, 69.9f); CHECK_INT(l, THERM_OK);
    l = therm_next(l, 70.0f); CHECK_INT(l, THERM_WARM);
    l = therm_next(l, 79.9f); CHECK_INT(l, THERM_WARM);
    l = therm_next(l, 80.0f); CHECK_INT(l, THERM_HOT);

    /* Hysteresis: HOT holds until the reading falls below 75, not at 79.9. */
    l = therm_next(l, 79.9f); CHECK_INT(l, THERM_HOT);
    l = therm_next(l, 76.0f); CHECK_INT(l, THERM_HOT);
    l = therm_next(l, 75.0f); CHECK_INT(l, THERM_HOT);   /* 75 itself still HOT */
    l = therm_next(l, 74.9f); CHECK_INT(l, THERM_WARM);  /* drops to WARM, not OK */

    /* WARM holds until the reading falls below 68, so it does not flicker at 70. */
    l = therm_next(l, 69.0f); CHECK_INT(l, THERM_WARM);
    l = therm_next(l, 68.0f); CHECK_INT(l, THERM_WARM);  /* 68 itself still WARM */
    l = therm_next(l, 67.9f); CHECK_INT(l, THERM_OK);
    /* From OK, 69 is not WARM: WARM needs 70 from below. */
    CHECK_INT(therm_next(THERM_OK, 69.0f), THERM_OK);

    /* A WARM reading does not make HOT: HOT needs 80 from below. */
    l = therm_next(THERM_OK, 78.0f); CHECK_INT(l, THERM_WARM);

    /* Sensor unavailable (-1000 sentinel) keeps the previous level. */
    CHECK_INT(therm_next(THERM_HOT, -1000.0f), THERM_HOT);
    CHECK_INT(therm_next(THERM_OK, -1000.0f), THERM_OK);
}
