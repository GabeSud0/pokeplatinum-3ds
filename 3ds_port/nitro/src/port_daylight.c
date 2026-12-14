/*
 * The time of day's light over the field outdoors (nitro_port_daylight.h).
 *
 * Adapted from Emerald 3DS (github.com/ZallaxDev/emerald-3ds, 0.6.0): the
 * hour keys follow its 3ds_daynight.c (sKeys) and the night veil its
 * ctr_voxel.c (VeilStrength), with its author's permission. Its keys tint
 * a neutral world; Platinum's own area lights already darken and colour
 * the field by the hour, so these are gentler: they warm the morning and
 * the evening, cool the night and lift its darks, and leave midday as the
 * game draws it.
 */

#include "nitro_port_daylight.h"

#include <math.h>
#include <time.h>

typedef struct {
    int minute;
    float gain[3], lift[3], veil[3], veilAmount;
} Key;

#define RGB8(r, g, b) { (r) / 255.0f, (g) / 255.0f, (b) / 255.0f }
#define NIGHT_VEIL RGB8(4, 10, 36)

static const Key sKeys[] = {
    /* night: moonlit, blue, the darks lifted a little */
    { 0,    { 0.66f, 0.75f, 0.96f }, { 0.000f, 0.004f, 0.016f }, NIGHT_VEIL, 0.90f },
    { 150,  { 0.64f, 0.74f, 0.96f }, { 0.000f, 0.004f, 0.016f }, NIGHT_VEIL, 0.95f },
    /* before dawn: the blue lifting */
    { 255,  { 0.74f, 0.80f, 0.97f }, { 0.004f, 0.006f, 0.016f }, NIGHT_VEIL, 0.75f },
    /* dawn: rose and peach */
    { 315,  { 1.04f, 0.93f, 0.90f }, { 0.020f, 0.008f, 0.020f }, RGB8(30, 14, 40), 0.30f },
    /* early morning: gold turning to white */
    { 390,  { 1.04f, 0.99f, 0.92f }, { 0.010f, 0.005f, 0.000f }, RGB8(30, 14, 40), 0.06f },
    /* clear morning: fresh */
    { 480,  { 0.99f, 1.00f, 1.02f }, { 0.000f, 0.000f, 0.000f }, RGB8(30, 14, 40), 0.00f },
    /* midday: the game's own colours */
    { 600,  { 1.00f, 1.00f, 1.00f }, { 0.000f, 0.000f, 0.000f }, RGB8(30, 14, 40), 0.00f },
    { 900,  { 1.00f, 1.00f, 1.00f }, { 0.000f, 0.000f, 0.000f }, RGB8(40, 20, 10), 0.00f },
    /* late afternoon: warm */
    { 990,  { 1.03f, 0.99f, 0.94f }, { 0.000f, 0.000f, 0.000f }, RGB8(40, 20, 10), 0.00f },
    /* golden hour */
    { 1050, { 1.04f, 0.97f, 0.89f }, { 0.010f, 0.005f, 0.000f }, RGB8(40, 20, 10), 0.08f },
    /* sunset: red-orange light, violet darks */
    { 1110, { 1.03f, 0.91f, 0.87f }, { 0.020f, 0.000f, 0.020f }, RGB8(36, 10, 40), 0.25f },
    /* the sun gone */
    { 1155, { 0.86f, 0.76f, 0.86f }, { 0.006f, 0.000f, 0.016f }, RGB8(20, 10, 40), 0.55f },
    /* blue hour */
    { 1200, { 0.74f, 0.80f, 0.98f }, { 0.004f, 0.006f, 0.016f }, NIGHT_VEIL, 0.75f },
    { 1290, { 0.66f, 0.75f, 0.96f }, { 0.000f, 0.004f, 0.016f }, NIGHT_VEIL, 0.90f },
};
#define KEYS ((int)(sizeof(sKeys) / sizeof(sKeys[0])))

static float smooth(float x)
{
    if (x <= 0.0f) return 0.0f;
    if (x >= 1.0f) return 1.0f;
    return x * x * (3.0f - 2.0f * x);
}

static float mix(float a, float b, float t)
{
    return a + (b - a) * t;
}

void NitroPort_DaylightAt(int minute, NitroDaylight *out)
{
    const Key *a, *b;
    int i, span, into;
    float t;

    minute %= 1440;
    if (minute < 0) minute += 1440;
    /* the key at or before it, and the next (the last wraps to the first) */
    i = KEYS - 1;
    while (i > 0 && sKeys[i].minute > minute) i--;
    a = &sKeys[i];
    b = &sKeys[(i + 1) % KEYS];
    span = (b->minute - a->minute + 1440) % 1440;
    into = (minute - a->minute + 1440) % 1440;
    t = span > 0 ? smooth((float)into / (float)span) : 0.0f;
    for (i = 0; i < 3; i++) {
        out->gain[i] = mix(a->gain[i], b->gain[i], t);
        out->lift[i] = mix(a->lift[i], b->lift[i], t);
        out->veil[i] = mix(a->veil[i], b->veil[i], t);
    }
    out->veilAmount = mix(a->veilAmount, b->veilAmount, t);
}

/* Emerald 3DS's VeilStrength: an ellipse round a point a little under the
 * middle (the player's feet) lit as it is, darker towards the edges, and
 * the far ground (the top) darker too. Here v grows downwards. */
#define VEIL_MOST 0.62f      /* the dark at a corner, at full strength */
#define VEIL_CENTRE_V 0.54f
#define VEIL_INNER 0.42f
#define VEIL_FAR 0.45f

float NitroPort_DaylightVeilShape(float u, float v)
{
    float dx = (u - 0.5f) / 0.60f, dy = (v - VEIL_CENTRE_V) / 0.64f;
    float edge = smooth((sqrtf(dx * dx + dy * dy) - VEIL_INNER) / (1.0f - VEIL_INNER));
    float far = smooth((0.38f - v) / 0.38f) * VEIL_FAR;

    return (1.0f - (1.0f - edge) * (1.0f - far)) * VEIL_MOST;
}

static volatile int sArea = -1;
static volatile int sEnabled = 1;
static volatile int sMinute = -1;

void NitroPort_DaylightSetArea(int archive)
{
    sArea = archive;
}

void NitroPort_DaylightSetEnabled(int on)
{
    sEnabled = on != 0;
}

int NitroPort_DaylightEnabled(void)
{
    return sEnabled;
}

void NitroPort_DaylightSetMinute(int minute)
{
    sMinute = minute;
}

int NitroPort_DaylightNow(NitroDaylight *out)
{
    int minute = sMinute;

    if (!sEnabled || sArea != 0) return 0;
    if (minute < 0) {
        time_t now = time(NULL);
        struct tm local;

        minute = 12 * 60;
        if (now != (time_t)-1 && localtime_r(&now, &local)) minute = local.tm_hour * 60 + local.tm_min;
    }
    NitroPort_DaylightAt(minute, out);
    return 1;
}
