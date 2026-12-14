/*
 * Tests for the time of day's look (src/port_daylight.c).
 */
#include <nitro_port_daylight.h>
#include <math.h>
#include <stdio.h>

static int sChecks, sFailures;
#define CHECK(cond) do { sChecks++; if (!(cond)) { sFailures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)
#define NEAR(a, b, eps) (fabs((double)(a) - (double)(b)) <= (eps))

int main(void)
{
    NitroDaylight d, e;
    int m, k;
    float worst = 0.0f;

    /* midday: the game's own colours, no veil */
    NitroPort_DaylightAt(12 * 60, &d);
    for (k = 0; k < 3; k++) {
        CHECK(NEAR(d.gain[k], 1.0f, 1e-6));
        CHECK(NEAR(d.lift[k], 0.0f, 1e-6));
    }
    CHECK(d.veilAmount == 0.0f);
    /* night: cooler (blue kept, red down) and veiled */
    NitroPort_DaylightAt(1 * 60, &d);
    CHECK(d.gain[2] > d.gain[0]);
    CHECK(d.veilAmount > 0.5f);
    /* no jumps from one minute to the next, midnight too */
    for (m = 0; m < 1440; m++) {
        NitroPort_DaylightAt(m, &d);
        NitroPort_DaylightAt(m + 1, &e);
        for (k = 0; k < 3; k++) {
            float g = fabsf(d.gain[k] - e.gain[k]);
            worst = g > worst ? g : worst;
            CHECK(d.gain[k] >= 0.0f && d.gain[k] <= 2.0f);
            CHECK(d.lift[k] >= 0.0f && d.lift[k] <= 1.0f);
        }
        CHECK(fabsf(d.veilAmount - e.veilAmount) < 0.02f);
    }
    CHECK(worst < 0.01f);
    NitroPort_DaylightAt(-60, &d);
    NitroPort_DaylightAt(23 * 60, &e);
    CHECK(NEAR(d.veilAmount, e.veilAmount, 1e-6));
    /* the veil: none round the player, most at the corners, the far ground darker than the near */
    CHECK(NitroPort_DaylightVeilShape(0.5f, 0.55f) < 0.01f);
    CHECK(NitroPort_DaylightVeilShape(0.0f, 0.0f) > 0.5f);
    CHECK(NitroPort_DaylightVeilShape(0.5f, 0.0f) > NitroPort_DaylightVeilShape(0.5f, 1.0f));
    /* only outdoors, only when on */
    NitroPort_DaylightSetMinute(60);
    NitroPort_DaylightSetArea(-1);
    CHECK(!NitroPort_DaylightNow(&d));
    NitroPort_DaylightSetArea(1);
    CHECK(!NitroPort_DaylightNow(&d));
    NitroPort_DaylightSetArea(0);
    CHECK(NitroPort_DaylightNow(&d));
    NitroPort_DaylightSetEnabled(0);
    CHECK(!NitroPort_DaylightNow(&d));

    printf("test_daylight: %d checks, %d failures\n", sChecks, sFailures);
    return sFailures ? 1 : 0;
}
