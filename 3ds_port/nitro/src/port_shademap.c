/*
 * The shade map (nitro_port_shademap.h): the ground's shade, worked out
 * for each point of it.
 */
#include <nitro_port_shademap.h>
#include <nitro_port_gx3d.h>
#include <nitro_port.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define N NITRO_SHADE_N
#define STEP (16.0f / NITRO_SHADE_PER_TILE)   /* (world units between points) */
#define UNKNOWN_H INT16_MIN
#define MODELS 64
#define CASTERS 512
#define MODEL_TRIS 2048
#define MODEL_CELLS 4096
#define LIST_WORDS 49152
/* (a caster not seen for this many frames is let go: its map's gone) */
#define CASTER_GONE 60
/* (the grid moves when the player is this many tiles from its middle) */
#define RECENTRE_TILES 8
/* (how far above the ground the shade is laid, world units) */
#define LIFT 1.0f
/* (corners of a quad further apart in height than this: not one ground) */
#define STEP_HEIGHT 3.0f

typedef struct ShadeModel {
    const void *key;
    uint32_t check;
    int32_t sx, sy, sz;
    float x0, z0, top;          /* (its columns' corner, world units from where it stands; its top) */
    int nx, nz;
    int16_t *lo, *hi;           /* (each column's lowest and highest, sixteenths of a unit; lo > hi: none) */
    int ok;
} ShadeModel;

typedef struct ShadeCaster {
    int model;
    float x, y, z;
    uint32_t seen;
    uint8_t stamped;
} ShadeCaster;

static ShadeModel sModels[MODELS];
static unsigned sModelCount, sModelNext;
static ShadeCaster sCasters[CASTERS];
static unsigned sCasterCount;

static uint8_t sShade[N * N];
static int16_t sHeight[N * N];   /* (eighths of a unit) */
static int sOriginX, sOriginZ;   /* (world units: the grid's first point) */
static int sHaveOrigin;
static int sMinX, sMinZ, sMaxX, sMaxZ;   /* (the points touched since the grid was cleared) */
static int sDirty;               /* (a caster stamped since the last list) */

static uint32_t sLists[2][LIST_WORDS];
static uint32_t sListWords[2];
static int sListOriginX[2], sListOriginZ[2];
static int sShown = -1;          /* (the list drawn; -1 none) */
static uint8_t sShownShade[N * N];   /* (the shown list's shade, for NitroPort_ShadeAt) */
static int sShownOX, sShownOZ;

static uint32_t sFrame;
static int sSun;
static int32_t sWay[3];
static int sHaveWay;
static unsigned long sLines;
static unsigned sListsMade, sQuads;

static void grid_clear(void);

/* ---------------------------------------------------------------- models */

static uint32_t list_check(const void *const *lists, const uint32_t *bytes, uint32_t count)
{
    uint32_t h = 2166136261u, i, k;
    for (i = 0; i < count; i++) {
        const uint32_t *w = lists[i];
        h = (h ^ bytes[i]) * 16777619u;
        h = (h ^ (uint32_t)(uintptr_t)lists[i]) * 16777619u;
        for (k = 0; w && k < bytes[i] / 4u && k < 16u; k++) h = (h ^ w[k]) * 16777619u;
    }
    return h;
}

static void model_free(ShadeModel *m)
{
    free(m->lo);
    free(m->hi);
    memset(m, 0, sizeof(*m));
}

static void column_put(ShadeModel *m, float x, float y, float z)
{
    int cx = (int)floorf(x - m->x0), cz = (int)floorf(z - m->z0);
    int16_t v;
    float s = y * 16.0f;
    if (cx < 0 || cz < 0 || cx >= m->nx || cz >= m->nz) return;
    v = (int16_t)(s < -32000.0f ? -32000.0f : s > 32000.0f ? 32000.0f : s);
    if (v < m->lo[cz * m->nx + cx]) m->lo[cz * m->nx + cx] = v;
    if (v > m->hi[cz * m->nx + cx]) m->hi[cz * m->nx + cx] = v;
}

/* (a model's columns, from its triangles; -1 if it has none or is too big) */
static int model_make(const void *key, const void *const *lists, const uint32_t *bytes, uint32_t count,
                      int32_t posScale, int32_t flatY, int32_t sx, int32_t sy, int32_t sz)
{
    static int32_t tris[MODEL_TRIS][3][3];
    const uint32_t check = list_check(lists, bytes, count);
    const float k = (float)posScale / 4096.0f / 4096.0f;
    const float fx = (float)sx / 4096.0f, fy = (float)sy / 4096.0f, fz = (float)sz / 4096.0f;
    float lo[3] = { 1e9f, 1e9f, 1e9f }, hi[3] = { -1e9f, -1e9f, -1e9f };
    uint32_t n, t, i;
    ShadeModel *m;

    for (i = 0; i < sModelCount; i++) {
        m = &sModels[i];
        if (m->key == key && m->check == check && m->sx == sx && m->sy == sy && m->sz == sz)
            return m->ok ? (int)i : -1;
    }
    /* (a slot: a free one, else the next in turn; casters of the one let
     * go are let go too) */
    if (sModelCount < MODELS) {
        i = sModelCount++;
    } else {
        i = sModelNext;
        sModelNext = (sModelNext + 1u) % MODELS;
        int gone = 0;
        for (t = 0; t < sCasterCount;) {
            if (sCasters[t].model == (int)i) {
                sCasters[t] = sCasters[--sCasterCount];
                gone = 1;
            } else {
                t++;
            }
        }
        if (gone) grid_clear();
    }
    m = &sModels[i];
    model_free(m);
    m->key = key;
    m->check = check;
    m->sx = sx;
    m->sy = sy;
    m->sz = sz;

    n = NitroPort_Gx3dListTriangles(lists, bytes, count, flatY, tris, MODEL_TRIS);
    if (!n || posScale <= 0) return -1;
    for (t = 0; t < n; t++)
        for (i = 0; i < 3; i++) {
            const float v[3] = { tris[t][i][0] * k * fx, tris[t][i][1] * k * fy, tris[t][i][2] * k * fz };
            unsigned c;
            for (c = 0; c < 3; c++) {
                if (v[c] < lo[c]) lo[c] = v[c];
                if (v[c] > hi[c]) hi[c] = v[c];
            }
        }
    m->x0 = floorf(lo[0]);
    m->z0 = floorf(lo[2]);
    m->nx = (int)ceilf(hi[0]) - (int)m->x0 + 1;
    m->nz = (int)ceilf(hi[2]) - (int)m->z0 + 1;
    m->top = hi[1];
    if (m->nx <= 0 || m->nz <= 0 || m->nx * m->nz > MODEL_CELLS || hi[1] <= 0.5f) return -1;
    m->lo = malloc((size_t)m->nx * m->nz * sizeof(*m->lo));
    m->hi = malloc((size_t)m->nx * m->nz * sizeof(*m->hi));
    if (!m->lo || !m->hi) {
        model_free(m);
        return -1;
    }
    for (t = 0; t < (uint32_t)(m->nx * m->nz); t++) {
        m->lo[t] = INT16_MAX;
        m->hi[t] = INT16_MIN;
    }
    /* (each triangle sampled a third of a unit apart: every column it
     * crosses, its height there) */
    for (t = 0; t < n; t++) {
        float p[3][3], e = 0.0f;
        int steps, a, b;
        for (i = 0; i < 3; i++) {
            p[i][0] = tris[t][i][0] * k * fx;
            p[i][1] = tris[t][i][1] * k * fy;
            p[i][2] = tris[t][i][2] * k * fz;
        }
        for (i = 0; i < 3; i++) {
            const float *u = p[i], *w = p[(i + 1) % 3];
            const float d = fabsf(u[0] - w[0]) + fabsf(u[1] - w[1]) + fabsf(u[2] - w[2]);
            if (d > e) e = d;
        }
        steps = (int)ceilf(e * 3.0f);
        if (steps < 1) steps = 1;
        if (steps > 400) steps = 400;
        for (a = 0; a <= steps; a++)
            for (b = 0; a + b <= steps; b++) {
                const float u = (float)a / steps, v = (float)b / steps, w = 1.0f - u - v;
                column_put(m, u * p[0][0] + v * p[1][0] + w * p[2][0], u * p[0][1] + v * p[1][1] + w * p[2][1],
                           u * p[0][2] + v * p[1][2] + w * p[2][2]);
            }
    }
    m->ok = 1;
    return (int)(m - sModels);
}

/* ---------------------------------------------------------------- the grid */

static void grid_clear(void)
{
    unsigned i;
    memset(sShade, 0, sizeof(sShade));
    for (i = 0; i < N * N; i++) sHeight[i] = UNKNOWN_H;
    sMinX = sMinZ = N;
    sMaxX = sMaxZ = -1;
    for (i = 0; i < sCasterCount; i++) sCasters[i].stamped = 0;
    sDirty = 1;
}

/* (the ground's height at point (ix, iz), eighths; asked once) */
static int16_t point_height(int ix, int iz, float hint, NitroShadeHeight height, void *ctx)
{
    int16_t *h = &sHeight[iz * N + ix];
    if (*h == UNKNOWN_H) {
        int32_t y = 0;
        const int32_t x = (int32_t)((sOriginX + ix * STEP) * 4096.0f), z = (int32_t)((sOriginZ + iz * STEP) * 4096.0f);
        float f = hint;
        if (height && height(ctx, (int32_t)(hint * 4096.0f), x, z, &y)) f = (float)y / 4096.0f;
        f *= 8.0f;
        *h = (int16_t)(f < -32000.0f ? -32000.0f : f > 32000.0f ? 32000.0f : f);
    }
    return *h;
}

/* (whether the line from (x, y, z) towards the sun meets the caster) */
static int blocked(const ShadeModel *m, const ShadeCaster *c, float x, float y, float z, float dx, float dz)
{
    /* (the line: (x - dx t, y + t, z - dz t), t the height climbed; in the
     * model's own place) */
    float t0 = c->y - y, t1 = c->y + m->top - y, t, dt;
    const float len = sqrtf(dx * dx + dz * dz);
    if (t1 <= 0.0f) return 0;
    if (t0 < 0.0f) t0 = 0.0f;
    dt = len > 0.0f ? 0.45f / len : t1 - t0 + 1.0f;
    if (dt > 0.45f) dt = 0.45f;
    for (t = t0; t <= t1 + dt; t += dt) {
        const float lx = x - dx * t - c->x - m->x0, lz = z - dz * t - c->z - m->z0;
        const int cx = (int)floorf(lx), cz = (int)floorf(lz);
        int lo, hi;
        float ly;
        if (cx < 0 || cz < 0 || cx >= m->nx || cz >= m->nz) continue;
        lo = m->lo[cz * m->nx + cx];
        hi = m->hi[cz * m->nx + cx];
        if (lo > hi) continue;
        ly = (y + t - c->y) * 16.0f;
        /* (the line within the column's span over this step) */
        if (ly + dt * 16.0f >= (float)lo - 4.0f && ly <= (float)hi + 4.0f) return 1;
    }
    return 0;
}

/* (a caster's shade into the grid; the lines worked out) */
static unsigned stamp(ShadeCaster *c, NitroShadeHeight height, void *ctx)
{
    const ShadeModel *m = &sModels[c->model];
    const float wx = (float)sWay[0] / 4096.0f, wz = (float)sWay[1] / 4096.0f, len = (float)sWay[2] / 4096.0f;
    const float dx = wx * len, dz = wz * len;
    /* (where its shade may fall: its columns, and moved along the light by
     * its top; a point more round it for the quads' corners) */
    const float reach = m->top + 1.0f;
    float bx0 = c->x + m->x0, bz0 = c->z + m->z0, bx1 = bx0 + m->nx, bz1 = bz0 + m->nz;
    const float ex = dx * reach, ez = dz * reach;
    int ix0, iz0, ix1, iz1, ix, iz;
    unsigned lines = 0;
    if (ex < 0) bx0 += ex; else bx1 += ex;
    if (ez < 0) bz0 += ez; else bz1 += ez;
    ix0 = (int)floorf((bx0 - sOriginX) / STEP) - 1;
    iz0 = (int)floorf((bz0 - sOriginZ) / STEP) - 1;
    ix1 = (int)ceilf((bx1 - sOriginX) / STEP) + 1;
    iz1 = (int)ceilf((bz1 - sOriginZ) / STEP) + 1;
    if (ix0 < 0) ix0 = 0;
    if (iz0 < 0) iz0 = 0;
    if (ix1 > N - 1) ix1 = N - 1;
    if (iz1 > N - 1) iz1 = N - 1;
    c->stamped = 1;
    if (ix0 > ix1 || iz0 > iz1) return 0;
    for (iz = iz0; iz <= iz1; iz++)
        for (ix = ix0; ix <= ix1; ix++) {
            const float h = point_height(ix, iz, c->y, height, ctx) / 8.0f;
            const float px = sOriginX + ix * STEP, pz = sOriginZ + iz * STEP;
            unsigned hit = 0, s;
            uint8_t *shade = &sShade[iz * N + ix];
            /* (four lines a point, a quarter of the way across it each) */
            for (s = 0; s < 4u; s++) {
                const float ox = (s & 1u ? 0.25f : -0.25f) * STEP, oz = (s & 2u ? 0.25f : -0.25f) * STEP;
                hit += (unsigned)blocked(m, c, px + ox, h, pz + oz, dx, dz);
            }
            lines += 4u;
            if (hit) {
                /* (two lines of four blocked: a full shadow; one, half. Chosen
                 * from a preview, 2026-12-02: a quarter for each line was
                 * paler than every shadow beside it) */
                const unsigned v = hit >= 2u ? 255u : 128u;
                if (v > *shade) *shade = (uint8_t)v;
            }
            if (ix < sMinX) sMinX = ix;
            if (iz < sMinZ) sMinZ = iz;
            if (ix > sMaxX) sMaxX = ix;
            if (iz > sMaxZ) sMaxZ = iz;
        }
    sDirty = 1;
    return lines;
}

/* ---------------------------------------------------------------- the list */

typedef struct ListOut {
    uint32_t *w;
    uint32_t n, cap;
    int full;
} ListOut;

static void put(ListOut *o, uint32_t v)
{
    if (o->n < o->cap) o->w[o->n++] = v;
    else o->full = 1;
}

/* (a point as a quad strip's corner: its grey and place, eighths of a
 * unit from the list's origin) */
static void put_pair(ListOut *o, int ix, int iz)
{
    int k;
    put(o, 0x23202320u);   /* COLOR, VTX_16, COLOR, VTX_16 */
    for (k = 0; k < 2; k++) {
        const int i = (iz + k) * N + ix;
        const unsigned g = (sShade[i] * NITRO_SHADE_GREY + 127u) / 255u;
        const int32_t x = (int32_t)(ix * STEP * 8.0f), z = (int32_t)((iz + k) * STEP * 8.0f);
        const int32_t y = sHeight[i] + (int32_t)(LIFT * 8.0f);
        put(o, g | g << 5 | g << 10);
        put(o, ((uint32_t)x & 0xFFFFu) | ((uint32_t)y << 16));
        put(o, (uint32_t)z & 0xFFFFu);
    }
}

static int quad_on(int ix, int iz)
{
    const int i = iz * N + ix;
    const int16_t h[4] = { sHeight[i], sHeight[i + 1], sHeight[i + N], sHeight[i + N + 1] };
    int16_t lo = h[0], hi = h[0];
    int k;
    if (!(sShade[i] | sShade[i + 1] | sShade[i + N] | sShade[i + N + 1])) return 0;
    for (k = 0; k < 4; k++) {
        if (h[k] == UNKNOWN_H) return 0;
        if (h[k] < lo) lo = h[k];
        if (h[k] > hi) hi = h[k];
    }
    return (hi - lo) <= (int)(STEP_HEIGHT * 8.0f);
}

/* (the corners at column ix, rows iz and iz + 1, between those at ix - 1
 * and ix + 1: the same shade, the height half way) */
static int column_same(int ix, int iz)
{
    int k;
    for (k = 0; k < 2; k++) {
        const int i = (iz + k) * N + ix;
        if (sShade[i - 1] != sShade[i] || sShade[i + 1] != sShade[i]) return 0;
        if (sHeight[i] - sHeight[i - 1] != sHeight[i + 1] - sHeight[i]) return 0;
    }
    return 1;
}

static void list_make(void)
{
    const int slot = sShown == 0 ? 1 : 0;
    ListOut o = { sLists[slot], 0, LIST_WORDS - 8u, 0 };
    int ix, iz;
    unsigned quads = 0;
    for (iz = sMinZ; iz < sMaxZ && iz < N - 1; iz++) {
        ix = sMinX;
        while (ix < sMaxX && ix < N - 1) {
            int end;
            if (!quad_on(ix, iz)) {
                ix++;
                continue;
            }
            for (end = ix; end < sMaxX && end < N - 1 && quad_on(end, iz); end++) {
            }
            put(&o, 0x40u);   /* BEGIN_VTXS */
            put(&o, 3u);      /* quad strip */
            /* (a column whose corners carry on as the ones either side of
             * it do, the same shade and the ground's slope, left out: the
             * quads either side are one, drawn the same) */
            {
                const int first = ix;
                for (; ix <= end; ix++) {
                    if (ix != first && ix != end && column_same(ix, iz)) continue;
                    put_pair(&o, ix, iz);
                    if (ix != first) quads++;
                }
            }
            put(&o, 0x41u);   /* END_VTXS */
            ix = end + 1;
        }
    }
    sListWords[slot] = o.full ? 0u : o.n;
    sListOriginX[slot] = sOriginX;
    sListOriginZ[slot] = sOriginZ;
    sShown = slot;
    memcpy(sShownShade, sShade, sizeof(sShade));
    sShownOX = sOriginX;
    sShownOZ = sOriginZ;
    sListsMade++;
    sQuads = quads;
    sDirty = 0;
}

/* ---------------------------------------------------------------- frames */

void NitroPort_ShadeReset(void)
{
    unsigned i;
    for (i = 0; i < sModelCount; i++) model_free(&sModels[i]);
    sModelCount = sModelNext = 0;
    sCasterCount = 0;
    sHaveOrigin = 0;
    sHaveWay = 0;
    sShown = -1;
    sDirty = 0;
}

void NitroPort_ShadeFrame(int32_t x, int32_t z, const int32_t *way)
{
    const float px = (float)x / 4096.0f, pz = (float)z / 4096.0f;
    const int half = NITRO_SHADE_TILES / 2 * 16;
    unsigned i;
    sFrame++;
    sSun = way != NULL;
    if (!sSun) return;
    /* (the sun moved on: everything again. A step of about a degree, not
     * every 256th of the way: Emerald's steps are a quarter of an hour) */
    if (!sHaveWay || abs(way[0] - sWay[0]) > 64 || abs(way[1] - sWay[1]) > 64 ||
        abs(way[2] - sWay[2]) > sWay[2] / 32 + 16) {
        sWay[0] = way[0];
        sWay[1] = way[1];
        sWay[2] = way[2];
        sHaveWay = 1;
        if (sHaveOrigin) grid_clear();
    }
    /* (the player far from the grid's middle: the grid moves, everything again) */
    if (!sHaveOrigin || fabsf(px - (sOriginX + half)) > RECENTRE_TILES * 16 ||
        fabsf(pz - (sOriginZ + half)) > RECENTRE_TILES * 16) {
        sOriginX = (int)floorf(px / 16.0f) * 16 - half;
        sOriginZ = (int)floorf(pz / 16.0f) * 16 - half;
        sHaveOrigin = 1;
        grid_clear();
    }
    /* (casters gone: their map let go) */
    for (i = 0; i < sCasterCount;) {
        if (sFrame - sCasters[i].seen > CASTER_GONE) {
            const int was = sCasters[i].stamped;
            sCasters[i] = sCasters[--sCasterCount];
            if (was) grid_clear();
        } else {
            i++;
        }
    }
}

int NitroPort_ShadeCaster(const void *key, const void *const *lists, const uint32_t *bytes, uint32_t count,
                          int32_t posScale, int32_t flatY, int32_t x, int32_t y, int32_t z, int32_t sx,
                          int32_t sy, int32_t sz)
{
    const float fx = (float)x / 4096.0f, fy = (float)y / 4096.0f, fz = (float)z / 4096.0f;
    unsigned i;
    int model;
    if (!sSun) return 0;
    model = model_make(key, lists, bytes, count, posScale, flatY, sx, sy, sz);
    if (model < 0) return 0;
    for (i = 0; i < sCasterCount; i++) {
        ShadeCaster *c = &sCasters[i];
        if (c->model == model && c->x == fx && c->y == fy && c->z == fz) {
            c->seen = sFrame;
            return 1;
        }
    }
    if (sCasterCount >= CASTERS) return 0;
    sCasters[sCasterCount].model = model;
    sCasters[sCasterCount].x = fx;
    sCasters[sCasterCount].y = fy;
    sCasters[sCasterCount].z = fz;
    sCasters[sCasterCount].seen = sFrame;
    sCasters[sCasterCount].stamped = 0;
    sCasterCount++;
    return 1;
}

int NitroPort_ShadeWork(NitroShadeHeight height, void *ctx, uint32_t budget)
{
    unsigned i, used = 0, pending = 0;
    if (!sSun || !sHaveOrigin) return 0;
    for (i = 0; i < sCasterCount; i++) {
        if (sCasters[i].stamped) continue;
        if (used >= budget) {
            pending++;
            continue;
        }
        used += stamp(&sCasters[i], height, ctx);
    }
    sLines += used;
    if (pending || !sDirty) return 0;
    list_make();
    NitroPort_Log("[shade] the shade map: %u casters, %u models, %lu lines in all, list %u (%u quads, %u words)",
                  sCasterCount, sModelCount, sLines, sListsMade, sQuads, sListWords[sShown]);
    return 1;
}

const uint32_t *NitroPort_ShadeList(uint32_t *words, int32_t origin[3])
{
    if (!sSun || sShown < 0 || !sListWords[sShown]) {
        if (words) *words = 0;
        return NULL;
    }
    if (words) *words = sListWords[sShown];
    if (origin) {
        origin[0] = sListOriginX[sShown] * 4096;
        origin[1] = 0;
        origin[2] = sListOriginZ[sShown] * 4096;
    }
    return sLists[sShown];
}

unsigned NitroPort_ShadeAt(int32_t x, int32_t z)
{
    const int ix = (int)floorf(((float)x / 4096.0f - sShownOX) / STEP + 0.5f);
    const int iz = (int)floorf(((float)z / 4096.0f - sShownOZ) / STEP + 0.5f);
    if (sShown < 0 || ix < 0 || iz < 0 || ix >= N || iz >= N) return 0;
    return sShownShade[iz * N + ix];
}

void NitroPort_ShadeStats(unsigned *casters, unsigned *models, unsigned long *lines, unsigned *lists,
                          unsigned *quads)
{
    if (casters) *casters = sCasterCount;
    if (models) *models = sModelCount;
    if (lines) *lines = sLines;
    if (lists) *lists = sListsMade;
    if (quads) *quads = sQuads;
}
