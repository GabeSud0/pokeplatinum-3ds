#ifndef NITRO_PORT_DAYLIGHT_H
#define NITRO_PORT_DAYLIGHT_H

/*
 * The time of day's light over the field outdoors (remaster.txt `daynight`):
 * a palette for each hour laid over the 3D, on top of the game's own light
 * (its area lights, which already change with the hour), and at night a
 * veil that darkens the edges of the picture and the far ground.
 *
 * Adapted from Emerald 3DS (github.com/ZallaxDev/emerald-3ds, 0.6.0:
 * 3ds_daynight.c's hour keys, ctr_voxel.c's night veil), with its author's
 * permission.
 *
 * Per pixel of the 3D, colours 0..1:
 *   c = min(c * gain + lift, 1)
 *   c = c + (veil - c) * veilAmount * NitroPort_DaylightVeilShape(u, v)
 * The 3DS's compositor draws it with blending over the 3D (port_compose_pica.c),
 * the PC runner's pshot with the same numbers (main_pc.c). Plain C.
 */

typedef struct NitroDaylight {
    float gain[3];    /* multiplies the 3D (0..2) */
    float lift[3];    /* then added (0..1): the darks lifted, cool at night */
    float veil[3];    /* the night veil's colour */
    float veilAmount; /* how much of it at the edges (0 by day) */
} NitroDaylight;

/* The palette at a minute of the day (0..1439), mixed smoothly from the
 * hour keys. */
void NitroPort_DaylightAt(int minute, NitroDaylight *out);
/* How much of the veil a point of the picture takes: (u, v) from its top
 * left (0, 0) to its bottom right (1, 1); 0 around the player, 1 at the
 * corners. */
float NitroPort_DaylightVeilShape(float u, float v);

/* The field's light set (the game's area light archive: 0 outdoors, others
 * indoors and caves; -1 no field). From the game's area_light.c. */
void NitroPort_DaylightSetArea(int archive);
/* remaster.txt's `daynight` (on unless off). */
void NitroPort_DaylightSetEnabled(int on);
int NitroPort_DaylightEnabled(void);
/* A fixed minute of the day for the look (-1: the clock's). The PC
 * runner's `daytime` command. */
void NitroPort_DaylightSetMinute(int minute);
/* Now: 1 and the palette if the look applies (on, the field outdoors),
 * else 0. */
int NitroPort_DaylightNow(NitroDaylight *out);

#endif
