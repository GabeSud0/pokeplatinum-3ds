/*
 * The shade map: the sun shadows on the ground, worked out once for each
 * point of it instead of drawn for each thing that casts one (the idea of
 * the Emerald 3DS remaster's lighting, written afresh: a point of ground is
 * in the shade if the way from it to the sun is blocked).
 *
 * A grid of points over the ground round the player (NITRO_SHADE_TILES
 * tiles each way, NITRO_SHADE_PER_TILE points a tile), each one's shade
 * (0 lit .. 255 in full shadow) and the ground's height there; under it,
 * four places round each point (a quarter of the way across it each, a
 * unit apart), each shaded or not: two or more shaded, the point's in
 * full shadow, one, half (a soft edge). What casts (the casters):
 * - the small props (a bench, a sign): kept as columns, for each square
 *   of the model seen from above (a unit across) the lowest and the
 *   highest of its polygons there. A place is shaded where the line from
 *   it towards the sun passes through a column between its lowest and
 *   highest: the gap under a bench's seat lets the sun through, and
 *   ground higher than a caster's top isn't shaded by it;
 * - the land's trees (2026-12-02, step 2): each turned round its middle,
 *   how far across its leaves reach at each unit up
 *   (NitroPort_Gx3dTreeSolids, from their texture). Each unit up, that
 *   round slice is laid along the light onto the ground at the tree's
 *   foot's height, and the places inside it shaded: much less work than
 *   a line from each place, a forest being hundreds of trees.
 *
 * Worked out when something changes, a little each frame
 * (NitroPort_ShadeWork's budget, a caster a row of its reach at a time,
 * the list a few blocks at a time); until it's done the last finished map
 * stays drawn. The sun moving on: every caster again (the ground's heights
 * kept). The player walking away from the grid's middle: the grid moves
 * with what it had, and only the casters reaching its new edge are done.
 * A caster gone: its shade taken off where it fell, and the others there
 * done again (2026-12-03, step 5; first each of these the whole map). The finished map is a display list (NitroPort_ShadeList):
 * the flat stretches alike as rectangles, the rest strips of quads over
 * the shaded points, laid on the ground's heights, each corner's grey its
 * shade, in blocks the game sends only when the view may see them
 * (NitroPort_ShadeParts), as a building's soft edge is
 * (NITRO_GX3D_TAG_RIM: drawn by its grey, a pixel darkened once).
 *
 * Coordinates are the game's world, fx32 (16 units a tile). Plain C, on
 * the game's thread; the PC tests use it as the 3DS does.
 */
#ifndef NITRO_PORT_SHADEMAP_H
#define NITRO_PORT_SHADEMAP_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NITRO_SHADE_TILES 48
#define NITRO_SHADE_PER_TILE 8
#define NITRO_SHADE_N (NITRO_SHADE_TILES * NITRO_SHADE_PER_TILE)
/* (a full shadow's grey, of 31: a building's, NITRO_SHADOW_TREE_BLOB) */
#define NITRO_SHADE_GREY 26

/* The ground's height (fx32) at x, z (fx32) nearest yHint; 0 if there's
 * none known there. */
typedef int (*NitroShadeHeight)(void *ctx, int32_t yHint, int32_t x, int32_t z, int32_t *y);

/* A frame begins: the player at x, z (fx32), the light's way (as
 * NitroPort_SunWayNow gives it; NULL: no sun, nothing is drawn). */
void NitroPort_ShadeFrame(int32_t x, int32_t z, const int32_t *way);

/* A caster this frame: a model (key: its resource, the same every frame;
 * its shapes' lists, count of them, and posScale (fx32) for making its
 * columns the first time), standing at x, y, z with scale sx, sy, sz (all
 * fx32), not turned. Its shapes lying flat (under flatY in the lists' own
 * units) are its painted shadow, left out. 0 if it can't be kept. */
int NitroPort_ShadeCaster(const void *key, const void *const *lists, const uint32_t *bytes, uint32_t count,
                          int32_t posScale, int32_t flatY, int32_t x, int32_t y, int32_t z, int32_t sx,
                          int32_t sy, int32_t sz);

/* A tree this frame, turned round its middle (the land's trees:
 * NitroPort_Gx3dTreeSolids): radius[k] how far across it reaches (in
 * quarters of a unit) k to k + 1 units above its foot, steps of them;
 * check the same for trees of the same outline; its foot at x, y, z, its
 * size scale (fx32). 0 if it can't be kept. */
int NitroPort_ShadeSolid(uint32_t check, const uint8_t *radius, unsigned steps, int32_t x, int32_t y, int32_t z,
                         int32_t scale);

/* Work on the map: up to about budget work (a line from a place towards
 * the sun 8, a row of a tree's slice 1, a point 1, a block of the list
 * 128; at least a row of a caster's reach). height: the ground's. 1 when a
 * new list is finished this call. */
int NitroPort_ShadeWork(NitroShadeHeight height, void *ctx, uint32_t budget);

/* The list to draw (NULL: none), in words; drawn translated to origin
 * (fx32 x, y, z) and scaled by NITRO_SHADE_LIST_SCALE (a vertex's unit an
 * eighth of the world's). */
#define NITRO_SHADE_LIST_SCALE 512
const uint32_t *NitroPort_ShadeList(uint32_t *words, int32_t origin[3]);

/* The list's quads carry texture coordinates, a texel a point, not their
 * shade: drawn marked NitroPort_ShadeTag() (NITRO_GX3D_TAG_SHADEMAP, with
 * the list's slot and version), the renderer takes the shade from that
 * list's texels (2026-12-04: a quad for each shade was too many triangles
 * on a 3DS). Its size, texels a side (the list's TEXIMAGE_PARAM's). */
#define NITRO_SHADE_TEX_SIZE 512
uint32_t NitroPort_ShadeTag(void);
/* A list's texels (slot 0 or 1, NITRO_GX3D_TAG_SHADEMAP_SLOT): N by N,
 * row by row, how much of a full shadow in 255ths of NITRO_SHADE_GREY /
 * 31; *version its NITRO_GX3D_TAG_SHADEMAP_VERSION. */
const uint8_t *NitroPort_ShadeTexels(unsigned slot, uint32_t *version);
/* Those texels as a PICA A8 texture, NITRO_SHADE_TEX_SIZE a side, tiled
 * (rows bottom up, 8 by 8 tiles in Morton order); 0 past the grid. */
void NitroPort_ShadeTileA8(unsigned slot, uint8_t *tiled);

/* The list's parts (NitroPort_Gx3dSendParts: the view's only), count of
 * them; NULL with none. */
struct NitroGx3dPart;
const struct NitroGx3dPart *NitroPort_ShadeParts(uint32_t *count);

/* The shade (0-255) at x, z (fx32) on the finished map, from the four
 * points round it; 0 off it or with no sun. */
unsigned NitroPort_ShadeAt(int32_t x, int32_t z);

/* What a character or prop standing at x, z (fx32) is darkened by, for
 * NitroPort_Gx3dDim: its colours times a byte a channel (red the lowest)
 * in 255ths, by the shade there and the sun's strength; 0 in the sun. */
uint32_t NitroPort_ShadeDimAt(int32_t x, int32_t z);
/* The same for a shade (0-255) found another way (a building's shadow). */
uint32_t NitroPort_ShadeDim(unsigned shade);

/* For the log: casters kept, models (columns and trees), work done in all,
 * lists finished, quads in the last. */
void NitroPort_ShadeStats(unsigned *casters, unsigned *models, unsigned long *lines, unsigned *lists,
                          unsigned *quads);

/* For the log: a clock (its ticks), and NitroPort_ShadeWork's time since
 * the last NitroPort_ShadeTimes, in all and its longest call, and the
 * calls (then counted again from 0). Nothing counted with no clock. */
void NitroPort_ShadeSetClock(uint64_t (*clock)(void));
/* With that clock: NitroPort_ShadeWork stops once its call has taken
 * `ticks` (and no more than its budget), the work left for the next frame;
 * 0 (the default) no limit. */
void NitroPort_ShadeSetLimit(uint64_t ticks);
void NitroPort_ShadeTimes(uint64_t *ticks, uint64_t *longest, unsigned *calls);

/* Everything let go (a new field, the sun shadows off). */
void NitroPort_ShadeReset(void);

#ifdef __cplusplus
}
#endif

#endif
