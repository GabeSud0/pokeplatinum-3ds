/*
 * The shade map (nitro_port_shademap.h): the ground's shade, worked out
 * for each point of it.
 */
#include <nitro_port_shademap.h>
#include <nitro_port_gx3d.h>
#include <nitro_port_shadow.h>
#include <nitro_port.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define N NITRO_SHADE_N
#define STEP (16.0f / NITRO_SHADE_PER_TILE)   /* (world units between points) */
#define UNKNOWN_H INT16_MIN
#define MODELS 128
#define CASTERS 1024
#define CASTER_HASH 4096   /* (a power of two, over twice CASTERS) */
#define MODEL_TRIS 2048
#define MODEL_CELLS 4096
#define LIST_WORDS 196608
/* (the list's blocks, cells a side, and room for them all) */
#define BLOCK 32
#define PARTS (((N + BLOCK - 1) / BLOCK) * ((N + BLOCK - 1) / BLOCK))
/* (a caster not seen for this many frames is let go: its map's gone) */
#define CASTER_GONE 60
/* (the grid moves when the player is this many tiles from its middle) */
#define RECENTRE_TILES 8
/* (how far above the ground the shade is laid, world units) */
#define LIFT 1.0f
/* (how much lower than its foot a caster's shade is looked for: a ledge's
 * or a step's drop, world units) */
#define DROP 24.0f
/* (corners of a quad further apart in height than this: not one ground) */
#define STEP_HEIGHT 3.0f

typedef struct ShadeModel {
    const void *key;
    uint32_t check;
    int32_t sx, sy, sz;
    float x0, z0, top;          /* (its columns' corner, world units from where it stands; its top) */
    int nx, nz;
    int16_t *lo, *hi;           /* (each column's lowest and highest, sixteenths of a unit; lo > hi: none) */
    float *radius;              /* (a tree's: how far across it reaches, world units, each stepHeight up) */
    float stepHeight;
    int steps;
    int ok;
} ShadeModel;

typedef struct ShadeCaster {
    int model;
    float x, y, z;
    uint32_t seen;
    uint8_t stamped;
    uint8_t begun;              /* (its shade begun: a tree's slices laid; row the next row of its box to do) */
    int16_t row;
} ShadeCaster;

static ShadeModel sModels[MODELS];
static unsigned sModelCount, sModelNext;
static ShadeCaster sCasters[CASTERS];
static unsigned sCasterCount;
static int16_t sCasterHash[CASTER_HASH];   /* (a caster's index + 1, by its model and place; 0 none) */
static int sCastersMoved = 1;              /* (casters let go since the table was made) */

static uint8_t sShade[N * N];
#define SUB (2 * N)
static uint8_t sSub[SUB * SUB];  /* (the four places round each point, a unit apart: 1 shaded) */
static int16_t sHeight[N * N];   /* (eighths of a unit) */
static int sOriginX, sOriginZ;   /* (world units: the grid's first point) */
static int sHaveOrigin;
static int sMinX, sMinZ, sMaxX, sMaxZ;   /* (the points touched since the grid was cleared) */
static int sDirty;               /* (a caster stamped since the last list) */

static uint32_t sLists[2][LIST_WORDS];
static uint32_t sListWords[2];
static NitroGx3dPart sParts[2][PARTS];
static uint32_t sPartCount[2];
static int sListOriginX[2], sListOriginZ[2];
static int sShown = -1;          /* (the list drawn; -1 none) */
static uint8_t sShownShade[N * N];   /* (the shown list's shade, for NitroPort_ShadeAt) */
/* (each list's shade as its texture's texels: how much of a full shadow,
 * 255ths of NITRO_SHADE_GREY / 31, each point one; made when the list is
 * done, its version that list's number) */
static uint8_t sTexels[2][N * N];
static uint32_t sTexVersion[2];
static int sShownOX, sShownOZ;

static uint32_t sFrame;
static float sPlayerX, sPlayerZ;   /* (world units: the player, NitroPort_ShadeFrame's) */
static int sSun;
static int32_t sWay[3];
static int sHaveWay;
static unsigned long sLines;
static unsigned sListsMade, sQuads;

static void grid_clear(int ground);
static void list_stop(void);

/* (floor and ceiling to an int without floorf and ceilf: library calls on a
 * 3DS, and on a PC in 32 bits; the line's steps went 6 times faster) */
static inline int ifloor(float v)
{
    const int i = (int)v;
    return i - (v < (float)i);
}
static inline int iceil(float v)
{
    const int i = (int)v;
    return i + (v > (float)i);
}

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
    free(m->radius);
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

/* (a slot for a new model: a free one, else the next in turn; casters of
 * the one let go are let go too) */
static unsigned model_slot(void)
{
    unsigned i, t;
    if (sModelCount < MODELS) {
        i = sModelCount++;
    } else {
        int gone = 0;
        i = sModelNext;
        sModelNext = (sModelNext + 1u) % MODELS;
        for (t = 0; t < sCasterCount;) {
            if (sCasters[t].model == (int)i) {
                sCasters[t] = sCasters[--sCasterCount];
                gone = 1;
            } else {
                t++;
            }
        }
        if (gone) grid_clear(0);
        sCastersMoved = 1;
    }
    model_free(&sModels[i]);
    return i;
}

static int model_find(const void *key, uint32_t check, int32_t sx, int32_t sy, int32_t sz)
{
    unsigned i;
    for (i = 0; i < sModelCount; i++) {
        const ShadeModel *m = &sModels[i];
        if (m->key == key && m->check == check && m->sx == sx && m->sy == sy && m->sz == sz) return m->ok ? (int)i : -2;
    }
    return -1;
}

static int model_columns(ShadeModel *m)
{
    int t;
    m->lo = malloc((size_t)m->nx * m->nz * sizeof(*m->lo));
    m->hi = malloc((size_t)m->nx * m->nz * sizeof(*m->hi));
    if (!m->lo || !m->hi) {
        model_free(m);
        return 0;
    }
    for (t = 0; t < m->nx * m->nz; t++) {
        m->lo[t] = INT16_MAX;
        m->hi[t] = INT16_MIN;
    }
    return 1;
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

    {
        const int found = model_find(key, check, sx, sy, sz);
        if (found != -1) return found < 0 ? -1 : found;
    }
    i = model_slot();
    m = &sModels[i];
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
    if (!model_columns(m)) return -1;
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

/* (the shade all worked out again; ground: the ground's heights too, the
 * grid moved. They stay as the sun moves on: asking the collision for
 * them was the most of the work) */
static void grid_clear(int ground)
{
    unsigned i;
    list_stop();
    memset(sShade, 0, sizeof(sShade));
    memset(sSub, 0, sizeof(sSub));
    if (ground)
        for (i = 0; i < N * N; i++) sHeight[i] = UNKNOWN_H;
    sMinX = sMinZ = N;
    sMaxX = sMaxZ = -1;
    for (i = 0; i < sCasterCount; i++) sCasters[i].stamped = sCasters[i].begun = 0;
    sDirty = 1;
}

static int caster_box(const ShadeCaster *c, const ShadeModel *m, float dx, float dz, int box[4]);

/* (the casters whose shade may fall in points x0..x1, z0..z1 worked out
 * again: their shade only ever added, the same twice) */
static void restamp_over(int x0, int z0, int x1, int z1)
{
    const float wx = (float)sWay[0] / 4096.0f, wz = (float)sWay[1] / 4096.0f, len = (float)sWay[2] / 4096.0f;
    unsigned i;
    int box[4];
    for (i = 0; i < sCasterCount; i++) {
        ShadeCaster *c = &sCasters[i];
        if (!c->stamped && !c->begun) continue;
        if (!caster_box(c, &sModels[c->model], wx * len, wz * len, box)) continue;
        if (box[0] > x1 || box[2] < x0 || box[1] > z1 || box[3] < z0) continue;
        c->stamped = c->begun = 0;
    }
    sDirty = 1;
}

/* (a caster gone, its map let go: its shade taken off where it fell, and
 * the others' there again. First the whole map again, 2026-12-02) */
static void caster_gone(const ShadeCaster *gone)
{
    const float wx = (float)sWay[0] / 4096.0f, wz = (float)sWay[1] / 4096.0f, len = (float)sWay[2] / 4096.0f;
    int box[4], iz;
    if (!caster_box(gone, &sModels[gone->model], wx * len, wz * len, box)) return;
    list_stop();
    for (iz = box[1]; iz <= box[3]; iz++) {
        memset(&sShade[iz * N + box[0]], 0, (size_t)(box[2] - box[0] + 1));
        memset(&sSub[(2 * iz) * SUB + 2 * box[0]], 0, (size_t)(2 * (box[2] - box[0] + 1)));
        memset(&sSub[(2 * iz + 1) * SUB + 2 * box[0]], 0, (size_t)(2 * (box[2] - box[0] + 1)));
    }
    restamp_over(box[0], box[1], box[2], box[3]);
}

/* (the grid moved by mx, mz points, the player gone on: what it had kept
 * where it still is, heights and shade; the casters whose shade may fall
 * on the new edge worked out again. First everything again, 2026-12-02,
 * a second or more with no shade at the edge after each 8 tiles) */
static void grid_shift(int mx, int mz)
{
    const int keepX = N - abs(mx), keepZ = N - abs(mz);
    int iz, k;
    if (keepX <= 0 || keepZ <= 0) {
        grid_clear(1);
        return;
    }
    list_stop();
    /* (rows from the side they move from, so none is overwritten before it's moved) */
    for (k = 0; k < N; k++) {
        const int z = mz >= 0 ? k : N - 1 - k, from = z + mz;
        if (from < 0 || from >= N) {
            memset(&sShade[z * N], 0, N);
            for (iz = 0; iz < N; iz++) sHeight[z * N + iz] = UNKNOWN_H;
            memset(&sSub[(2 * z) * SUB], 0, 2 * SUB);
            continue;
        }
        {
            const int dst = mx >= 0 ? 0 : -mx, src = mx >= 0 ? mx : 0, edge = mx >= 0 ? keepX : 0;
            memmove(&sShade[z * N + dst], &sShade[from * N + src], (size_t)keepX);
            memmove(&sHeight[z * N + dst], &sHeight[from * N + src], (size_t)keepX * sizeof(*sHeight));
            memmove(&sSub[(2 * z) * SUB + 2 * dst], &sSub[(2 * from) * SUB + 2 * src], (size_t)(2 * keepX));
            memmove(&sSub[(2 * z + 1) * SUB + 2 * dst], &sSub[(2 * from + 1) * SUB + 2 * src], (size_t)(2 * keepX));
            memset(&sShade[z * N + edge], 0, (size_t)(N - keepX));
            for (iz = 0; iz < N - keepX; iz++) sHeight[z * N + edge + iz] = UNKNOWN_H;
            memset(&sSub[(2 * z) * SUB + 2 * edge], 0, (size_t)(2 * (N - keepX)));
            memset(&sSub[(2 * z + 1) * SUB + 2 * edge], 0, (size_t)(2 * (N - keepX)));
        }
    }
    /* (what's been touched, where it is now) */
    sMinX -= mx;
    sMaxX -= mx;
    sMinZ -= mz;
    sMaxZ -= mz;
    if (sMinX < 0) sMinX = 0;
    if (sMinZ < 0) sMinZ = 0;
    if (sMaxX > N - 1) sMaxX = N - 1;
    if (sMaxZ > N - 1) sMaxZ = N - 1;
    /* (the new edge: a strip along x, one along z; a caster half done
     * is done again) */
    for (k = 0; k < (int)sCasterCount; k++)
        if (sCasters[k].begun && !sCasters[k].stamped) sCasters[k].begun = 0;
    if (mx > 0) restamp_over(keepX - 1, 0, N - 1, N - 1);
    if (mx < 0) restamp_over(0, 0, -mx, N - 1);
    if (mz > 0) restamp_over(0, keepZ - 1, N - 1, N - 1);
    if (mz < 0) restamp_over(0, 0, N - 1, -mz);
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
    /* (only where the line is over the columns: x - dx t from the model's
     * corner between 0 and nx, z likewise) */
    {
        const float ax = x - c->x - m->x0, az = z - c->z - m->z0;
        const float a[2] = { ax, az }, d[2] = { dx, dz }, w[2] = { (float)m->nx, (float)m->nz };
        int k;
        for (k = 0; k < 2; k++) {
            if (d[k] > 1e-6f || d[k] < -1e-6f) {
                float ta = (a[k] - w[k]) / d[k], tb = a[k] / d[k];
                if (ta > tb) {
                    const float q = ta;
                    ta = tb;
                    tb = q;
                }
                if (ta - 0.5f > t0) t0 = ta - 0.5f;
                if (tb + 0.5f < t1) t1 = tb + 0.5f;
            } else if (a[k] < 0.0f || a[k] >= w[k]) {
                return 0;
            }
        }
        if (t0 < 0.0f) t0 = 0.0f;
        if (t0 > t1) return 0;
    }
    dt = len > 0.0f ? 0.45f / len : t1 - t0 + 1.0f;
    if (dt > 0.45f) dt = 0.45f;
    for (t = t0; t <= t1 + dt; t += dt) {
        const float lx = x - dx * t - c->x - m->x0, lz = z - dz * t - c->z - m->z0;
        const int cx = ifloor(lx), cz = ifloor(lz);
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

/* (a point's shade from its four lines: two or more blocked a full
 * shadow, one half. Chosen from a preview, 2026-12-02: a quarter for each
 * line was paler than every shadow beside it) */
static void shade_points(int ix0, int iz0, int ix1, int iz1, float hint, NitroShadeHeight height, void *ctx)
{
    int ix, iz;
    for (iz = iz0; iz <= iz1; iz++)
        for (ix = ix0; ix <= ix1; ix++) {
            const uint8_t *a = &sSub[(2 * iz) * SUB + 2 * ix], *b = a + SUB;
            const unsigned hit = a[0] + a[1] + b[0] + b[1];
            sShade[iz * N + ix] = (uint8_t)(hit >= 2u ? 255u : hit ? 128u : 0u);
            point_height(ix, iz, hint, height, ctx);
        }
    if (ix0 < sMinX) sMinX = ix0;
    if (iz0 < sMinZ) sMinZ = iz0;
    if (ix1 > sMaxX) sMaxX = ix1;
    if (iz1 > sMaxZ) sMaxZ = iz1;
    sDirty = 1;
}

/* (where a caster's shade may fall, in points: its columns, and moved
 * along the light by its top; a point more round it for the quads'
 * corners. 0 if none of it is on the grid) */
static int caster_box(const ShadeCaster *c, const ShadeModel *m, float dx, float dz, int box[4])
{
    const float reach = m->top + 1.0f + DROP;
    float bx0 = c->x + m->x0, bz0 = c->z + m->z0, bx1 = bx0 + m->nx, bz1 = bz0 + m->nz;
    const float ex = dx * reach, ez = dz * reach;
    if (ex < 0) bx0 += ex; else bx1 += ex;
    if (ez < 0) bz0 += ez; else bz1 += ez;
    box[0] = (int)floorf((bx0 - sOriginX) / STEP) - 1;
    box[1] = (int)floorf((bz0 - sOriginZ) / STEP) - 1;
    box[2] = (int)ceilf((bx1 - sOriginX) / STEP) + 1;
    box[3] = (int)ceilf((bz1 - sOriginZ) / STEP) + 1;
    if (box[0] < 0) box[0] = 0;
    if (box[1] < 0) box[1] = 0;
    if (box[2] > N - 1) box[2] = N - 1;
    if (box[3] > N - 1) box[3] = N - 1;
    return box[0] <= box[2] && box[1] <= box[3];
}

/* (a model's shade: a line towards the sun from each of the four places
 * round each point that isn't shaded yet; the work done, in lines' steps.
 * A row of its box at a time from c->row, up to budget: c->stamped once
 * the last is done) */
static unsigned stamp_lines(ShadeCaster *c, const ShadeModel *m, float dx, float dz, NitroShadeHeight height,
                            void *ctx, unsigned budget)
{
    int box[4], ix, iz;
    unsigned work = 0, s;
    if (!caster_box(c, m, dx, dz, box)) {
        c->stamped = 1;
        return 0;
    }
    if (!c->begun) {
        c->begun = 1;
        c->row = (int16_t)box[1];
    }
    for (iz = c->row; iz <= box[3] && work < budget; iz++) {
        for (ix = box[0]; ix <= box[2]; ix++) {
            const float h = point_height(ix, iz, c->y, height, ctx) / 8.0f;
            const float px = sOriginX + ix * STEP, pz = sOriginZ + iz * STEP;
            for (s = 0; s < 4u; s++) {
                uint8_t *sub = &sSub[(2 * iz + (s >> 1)) * SUB + 2 * ix + (s & 1u)];
                const float ox = (s & 1u ? 0.25f : -0.25f) * STEP, oz = (s & 2u ? 0.25f : -0.25f) * STEP;
                if (*sub) continue;
                *sub = (uint8_t)blocked(m, c, px + ox, h, pz + oz, dx, dz);
                work += 8u;
            }
        }
        shade_points(box[0], iz, box[2], iz, c->y, height, ctx);
    }
    c->row = (int16_t)iz;
    if (iz > box[3]) c->stamped = 1;
    return work + 1u;
}

/* (a disc of the four places round each point, at x, z of radius r, all
 * world units, shaded where the ground is at y (eighths, within half a
 * unit); the rows) */
static unsigned disc(float x, float z, float r, int y)
{
    const float bx = (float)sOriginX - STEP * 0.25f, bz = (float)sOriginZ - STEP * 0.25f;   /* (place 0's) */
    int sz0 = iceil(z - r - bz), sz1 = ifloor(z + r - bz), sz;
    if (sz0 < 0) sz0 = 0;
    if (sz1 > SUB - 1) sz1 = SUB - 1;
    for (sz = sz0; sz <= sz1; sz++) {
        const float dz = bz + (float)sz - z, half = sqrtf(r * r - dz * dz > 0.0f ? r * r - dz * dz : 0.0f);
        const int16_t *ground = &sHeight[(sz >> 1) * N];
        uint8_t *row = &sSub[sz * SUB];
        int sx0 = iceil(x - half - bx), sx1 = ifloor(x + half - bx), sx;
        if (sx0 < 0) sx0 = 0;
        if (sx1 > SUB - 1) sx1 = SUB - 1;
        for (sx = sx0; sx <= sx1; sx++)
            if (ground[sx >> 1] - y <= 4 && y - ground[sx >> 1] <= 4) row[sx] = 1;
    }
    return sz1 >= sz0 ? (unsigned)(sz1 - sz0 + 1) : 0u;
}

/* (whether a tree shades the place at x, z on ground g high, world units:
 * the line from it towards the sun through any of its slices) */
static int solid_over(const ShadeCaster *c, const ShadeModel *m, float dx, float dz, float x, float z, float g)
{
    /* (the line's way across the ground from the tree's middle: a - d t,
     * t the height climbed. Only the slices where it's within the tree's
     * widest reach (-x0, rounded up) are looked at: those heights round
     * where it passes nearest the middle, none if never that near) */
    const float ax = x - c->x, az = z - c->z, dd = dx * dx + dz * dz, rmax = -m->x0;
    const float base = c->y - g;   /* (slice k's height above the place: base + (k + 0.25 + 0.5 h) step) */
    int k, h, k0 = 0, k1 = m->steps - 1;
    if (dd > 1e-6f) {
        const float ad = ax * dx + az * dz, tmid = ad / dd, near2 = ax * ax + az * az - ad * tmid;
        float span;
        if (near2 > rmax * rmax) return 0;
        span = sqrtf((rmax * rmax - near2) / dd);
        k0 = ifloor((tmid - span - base) / m->stepHeight - 0.75f);
        k1 = iceil((tmid + span - base) / m->stepHeight);
        if (k0 < 0) k0 = 0;
        if (k1 > m->steps - 1) k1 = m->steps - 1;
    } else if (ax * ax + az * az > rmax * rmax) {
        return 0;
    }
    for (k = k0; k <= k1; k++) {
        const float r = m->radius[k];
        if (r <= 0.0f) continue;
        for (h = 0; h < 2; h++) {
            const float t = base + ((float)k + 0.25f + 0.5f * (float)h) * m->stepHeight;
            float qx, qz;
            if (t < 0.0f) continue;
            qx = ax - dx * t;
            qz = az - dz * t;
            if (qx * qx + qz * qz <= r * r) return 1;
        }
    }
    return 0;
}

/* (a tree's shade: each unit up its round slice, laid along the light
 * onto the ground at its foot's height, half a unit apart; where the
 * ground is higher or lower (a ledge, a step, a slope; 2026-12-03, step
 * 3), each place's own line towards the sun through the slices. The work:
 * the rows, the points, and the places worked out alone) */
static unsigned stamp_solid(ShadeCaster *c, const ShadeModel *m, float dx, float dz, NitroShadeHeight height,
                            void *ctx, unsigned budget)
{
    int box[4], k, h, ix, iz, foot = (int)lroundf(c->y * 8.0f);
    float lift = 0.0f;
    unsigned work = 0, s;
    if (!caster_box(c, m, dx, dz, box)) {
        c->stamped = 1;
        return 0;
    }
    if (!c->begun) {
        for (iz = box[1]; iz <= box[3]; iz++)
            for (ix = box[0]; ix <= box[2]; ix++) point_height(ix, iz, c->y, height, ctx);
        work += (unsigned)((box[2] - box[0] + 1) * (box[3] - box[1] + 1));
    }
    /* (the slices laid on the ground under its foot, as high as it is
     * there: a land tree's foot is most of a unit above the collision's
     * ground, and laid at the foot's own height no place matched, each one
     * worked out alone, 2026-12-03) */
    {
        const int fx = (int)lroundf((c->x - sOriginX) / STEP), fz = (int)lroundf((c->z - sOriginZ) / STEP);
        if (fx >= 0 && fz >= 0 && fx < N && fz < N && sHeight[fz * N + fx] != UNKNOWN_H &&
            sHeight[fz * N + fx] <= foot && foot - sHeight[fz * N + fx] <= 16) {
            lift = (float)(foot - sHeight[fz * N + fx]) / 8.0f;
            foot = sHeight[fz * N + fx];
        }
    }
    if (!c->begun) {
        for (k = 0; k < m->steps; k++) {
            const float r = m->radius[k];
            if (r <= 0.0f) continue;
            for (h = 0; h < 2; h++) {
                const float up = ((float)k + 0.25f + 0.5f * (float)h) * m->stepHeight + lift;
                work += disc(c->x + dx * up, c->z + dz * up, r, foot);
            }
        }
        c->begun = 1;
        c->row = (int16_t)box[1];
    }
    for (iz = c->row; iz <= box[3] && work < budget; iz++) {
        for (ix = box[0]; ix <= box[2]; ix++) {
            const int16_t g = sHeight[iz * N + ix];
            if (g == UNKNOWN_H || (g - foot <= 4 && foot - g <= 4)) continue;
            for (s = 0; s < 4u; s++) {
                uint8_t *sub = &sSub[(2 * iz + (s >> 1)) * SUB + 2 * ix + (s & 1u)];
                const float ox = (s & 1u ? 0.25f : -0.25f) * STEP, oz = (s & 2u ? 0.25f : -0.25f) * STEP;
                if (*sub) continue;
                *sub = (uint8_t)solid_over(c, m, dx, dz, sOriginX + ix * STEP + ox, sOriginZ + iz * STEP + oz,
                                           (float)g / 8.0f);
                work += 8u;
            }
        }
        shade_points(box[0], iz, box[2], iz, c->y, height, ctx);
    }
    c->row = (int16_t)iz;
    if (iz > box[3]) c->stamped = 1;
    return work + 1u;
}

/* (a caster's shade into the grid, up to about budget work: the work
 * done, c->stamped once it's all done) */
static unsigned stamp(ShadeCaster *c, NitroShadeHeight height, void *ctx, unsigned budget)
{
    const ShadeModel *m = &sModels[c->model];
    const float wx = (float)sWay[0] / 4096.0f, wz = (float)sWay[1] / 4096.0f, len = (float)sWay[2] / 4096.0f;
    return m->radius ? stamp_solid(c, m, wx * len, wz * len, height, ctx, budget)
                     : stamp_lines(c, m, wx * len, wz * len, height, ctx, budget);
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

/* (a texture coordinate, 12.4 texels: point p's texel's middle, and d
 * sixteenths of a point on) */
static uint32_t texcoord(int ps, int ds, int pt, int dt)
{
    return ((uint32_t)(ps * 16 + 8 + ds) & 0xFFFFu) | ((uint32_t)(pt * 16 + 8 + dt) << 16);
}

/* (a point as a quad strip's corner: its texel and place, eighths of a
 * unit from the list's origin) */
static void put_pair(ListOut *o, int ix, int iz)
{
    int k;
    put(o, 0x23222322u);   /* TEXCOORD, VTX_16, TEXCOORD, VTX_16 */
    for (k = 0; k < 2; k++) {
        const int i = (iz + k) * N + ix;
        const int32_t x = (int32_t)(ix * STEP * 8.0f), z = (int32_t)((iz + k) * STEP * 8.0f);
        const int32_t y = sHeight[i] + (int32_t)(LIFT * 8.0f);
        put(o, texcoord(ix, 0, iz + k, 0));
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
 * and ix + 1: the height half way; the shade is the texture's) */
static int column_same(int ix, int iz)
{
    int k;
    for (k = 0; k < 2; k++) {
        const int i = (iz + k) * N + ix;
        if (sHeight[i] - sHeight[i - 1] != sHeight[i + 1] - sHeight[i]) return 0;
    }
    return 1;
}

static uint8_t sTaken[N * N];   /* (cells drawn as part of a rectangle) */

/* (cells x0..x1, z0..z1, all flat and alike, as one quad, an eighth of a
 * unit bigger each way: where its edge meets the strips beside it, at
 * their corners between its own, no gap shows; a pixel there is darkened
 * once whichever covers it) */
static void put_rect(ListOut *o, int x0, int z0, int x1, int z1)
{
    const int i = z0 * N + x0;
    const int32_t y = sHeight[i] + (int32_t)(LIFT * 8.0f);
    const int32_t ax = (int32_t)(x0 * STEP * 8.0f) - 1, az = (int32_t)(z0 * STEP * 8.0f) - 1;
    const int32_t bx = (int32_t)((x1 + 1) * STEP * 8.0f) + 1, bz = (int32_t)((z1 + 1) * STEP * 8.0f) + 1;
    const int32_t cx[4] = { ax, ax, bx, bx }, cz[4] = { az, bz, bz, az };
    const uint32_t tc[4] = { texcoord(x0, -1, z0, -1), texcoord(x0, -1, z1 + 1, 1), texcoord(x1 + 1, 1, z1 + 1, 1),
                             texcoord(x1 + 1, 1, z0, -1) };
    int k;
    put(o, 0x40u);   /* BEGIN_VTXS */
    put(o, 1u);      /* quads */
    for (k = 0; k < 4; k++) {
        if (!(k & 1)) put(o, 0x23222322u);   /* TEXCOORD, VTX_16, TEXCOORD, VTX_16 */
        put(o, tc[k]);
        put(o, ((uint32_t)cx[k] & 0xFFFFu) | ((uint32_t)y << 16));
        put(o, (uint32_t)cz[k] & 0xFFFFu);
    }
    put(o, 0x41u);   /* END_VTXS */
}

/* (two heights the same for a rectangle: a quarter of a unit apart or
 * less, the ground's own steps where the collision's isn't level) */
static int same_height(int16_t a, int16_t b)
{
    return a - b <= 2 && b - a <= 2;
}

/* (a cell, the quad between points (ix, iz) and (ix + 1, iz + 1), drawn
 * whole: its corners the same height; the shade is the texture's, so
 * any shade (2026-12-04: by the shade too, a quad for each shade, and in
 * Veilstone the map was most of a scene's triangles, a 3DS's frames late)) */
static int cell_like(int ix, int iz, int i0)
{
    const int i = iz * N + ix;
    return !sTaken[i] && quad_on(ix, iz) && same_height(sHeight[i], sHeight[i0]) &&
           same_height(sHeight[i + 1], sHeight[i0]) && same_height(sHeight[i + N], sHeight[i0]) &&
           same_height(sHeight[i + N + 1], sHeight[i0]);
}

/* (the cells x0..x1, z0..z1 of the grid into the list: the flat cells
 * alike first, as rectangles, as wide as they go, then as many rows down
 * as are the same (2026-12-02, the trees: a forest's floor all in the
 * shade was 3,500 quads, a row of points each); the rest as strips, a row
 * each. The quads) */
static unsigned list_block(ListOut *o, int x0, int z0, int x1, int z1)
{
    int ix, iz;
    unsigned quads = 0;
    for (iz = z0; iz <= z1; iz++)
        for (ix = x0; ix <= x1; ix++) {
            int ex, ez, k, ok;
            const int i = iz * N + ix;
            if (!cell_like(ix, iz, i)) continue;
            for (ex = ix; ex + 1 <= x1 && cell_like(ex + 1, iz, i); ex++) {
            }
            for (ez = iz, ok = 1; ok && ez + 1 <= z1;) {
                for (k = ix; k <= ex && ok; k++) ok = cell_like(k, ez + 1, i);
                if (ok) ez++;
            }
            /* (one cell alone: left to the strips) */
            if (ex == ix && ez == iz) continue;
            for (k = iz; k <= ez; k++) memset(&sTaken[k * N + ix], 1, (size_t)(ex - ix + 1));
            put_rect(o, ix, iz, ex, ez);
            quads++;
        }
    for (iz = z0; iz <= z1; iz++) {
        ix = x0;
        while (ix <= x1) {
            int end;
            if (sTaken[iz * N + ix] || !quad_on(ix, iz)) {
                ix++;
                continue;
            }
            for (end = ix; end <= x1 && !sTaken[iz * N + end] && quad_on(end, iz); end++) {
            }
            put(o, 0x40u);   /* BEGIN_VTXS */
            put(o, 3u);      /* quad strip */
            /* (a column whose corners carry on as the ones either side of
             * it do, the same shade and the ground's slope, left out: the
             * quads either side are one, drawn the same) */
            {
                const int first = ix;
                for (; ix <= end; ix++) {
                    if (ix != first && ix != end && column_same(ix, iz)) continue;
                    put_pair(o, ix, iz);
                    if (ix != first) quads++;
                }
            }
            put(o, 0x41u);   /* END_VTXS */
            ix = end + 1;
        }
    }
    return quads;
}

/* (the list in blocks of BLOCK cells a side, each a part with its box: the
 * game sends those the view may see, NitroPort_Gx3dSendParts. Made a few
 * blocks a frame, nothing stamped meanwhile (list_stop: the grid changed
 * under it, made again); the last one drawn till it's done) */
static struct {
    int active, slot, bx, bz;
    ListOut o;
    unsigned quads, parts;
} sBuild;

static void list_stop(void)
{
    sBuild.active = 0;
}

static void list_start(void)
{
    sBuild.active = 1;
    sBuild.slot = sShown == 0 ? 1 : 0;
    sBuild.o.w = sLists[sBuild.slot];
    sBuild.o.n = 0;
    sBuild.o.cap = LIST_WORDS - 8u;
    sBuild.o.full = 0;
    sBuild.quads = sBuild.parts = 0;
    sBuild.bz = sMinZ / BLOCK * BLOCK;
    sBuild.bx = sMinX / BLOCK * BLOCK;
    memset(sTaken, 0, sizeof(sTaken));
    sDirty = 0;
}

/* (up to budget work, a block 128: 1 once the list is done and shown) */
static int list_more(unsigned budget)
{
    ListOut *o = &sBuild.o;
    const int slot = sBuild.slot;
    unsigned used = 0;
    while (sBuild.bz < sMaxZ && sBuild.bz < N - 1) {
        const int bx = sBuild.bx, bz = sBuild.bz;
        if (used >= budget) return 0;
        used += BLOCK * BLOCK / 8;
        sBuild.bx += BLOCK;
        if (sBuild.bx >= sMaxX || sBuild.bx >= N - 1) {
            sBuild.bx = sMinX / BLOCK * BLOCK;
            sBuild.bz += BLOCK;
        }
        if (bx >= sMaxX || bx >= N - 1) continue;
        {
            const int x0 = bx < sMinX ? sMinX : bx, z0 = bz < sMinZ ? sMinZ : bz;
            int x1 = bx + BLOCK - 1, z1 = bz + BLOCK - 1, ix, iz;
            const uint32_t at = o->n;
            int16_t lo = INT16_MAX, hi = INT16_MIN;
            if (x1 > sMaxX - 1) x1 = sMaxX - 1;
            if (x1 > N - 2) x1 = N - 2;
            if (z1 > sMaxZ - 1) z1 = sMaxZ - 1;
            if (z1 > N - 2) z1 = N - 2;
            sBuild.quads += list_block(o, x0, z0, x1, z1);
            if (o->n == at || o->full || sBuild.parts >= PARTS) continue;
            for (iz = z0; iz <= z1 + 1; iz++)
                for (ix = x0; ix <= x1 + 1; ix++) {
                    const int16_t h = sHeight[iz * N + ix];
                    if (h == UNKNOWN_H) continue;
                    if (h < lo) lo = h;
                    if (h > hi) hi = h;
                }
            sParts[slot][sBuild.parts].at = at;
            sParts[slot][sBuild.parts].words = o->n - at;
            sParts[slot][sBuild.parts].lo[0] = (int32_t)(x0 * STEP * 8.0f) - 1;
            sParts[slot][sBuild.parts].lo[1] = lo + (int32_t)(LIFT * 8.0f);
            sParts[slot][sBuild.parts].lo[2] = (int32_t)(z0 * STEP * 8.0f) - 1;
            sParts[slot][sBuild.parts].hi[0] = (int32_t)((x1 + 1) * STEP * 8.0f) + 1;
            sParts[slot][sBuild.parts].hi[1] = hi + (int32_t)(LIFT * 8.0f);
            sParts[slot][sBuild.parts].hi[2] = (int32_t)((z1 + 1) * STEP * 8.0f) + 1;
            sBuild.parts++;
        }
    }
    sPartCount[slot] = o->full ? 0u : sBuild.parts;
    sListWords[slot] = o->full ? 0u : o->n;
    sListOriginX[slot] = sOriginX;
    sListOriginZ[slot] = sOriginZ;
    sShown = slot;
    memcpy(sShownShade, sShade, sizeof(sShade));
    {
        unsigned i;
        for (i = 0; i < N * N; i++)
            sTexels[slot][i] = (uint8_t)((sShade[i] * NITRO_SHADE_GREY + 15u) / 31u);
        sTexVersion[slot] = sListsMade + 1u;
    }
    sShownOX = sOriginX;
    sShownOZ = sOriginZ;
    sListsMade++;
    sQuads = sBuild.quads;
    sBuild.active = 0;
    return 1;
}

/* ---------------------------------------------------------------- frames */

uint32_t NitroPort_ShadeTag(void)
{
    if (sShown < 0) return 0;
    return NITRO_GX3D_TAG_SHADEMAP | (uint32_t)sShown << 8 | (sTexVersion[sShown] & 0x7FFFu) << 9;
}

const uint8_t *NitroPort_ShadeTexels(unsigned slot, uint32_t *version)
{
    if (slot > 1u) return NULL;
    if (version) *version = sTexVersion[slot] & 0x7FFFu;
    return sTexels[slot];
}

/* (Morton order of x, y in an 8 by 8 tile, as the PICA lays its texels) */
static unsigned morton8(unsigned x, unsigned y)
{
    unsigned m = 0, b;
    for (b = 0; b < 3; b++) m |= ((x >> b) & 1u) << (2 * b) | ((y >> b) & 1u) << (2 * b + 1);
    return m;
}

void NitroPort_ShadeTileA8(unsigned slot, uint8_t *tiled)
{
    const unsigned w = NITRO_SHADE_TEX_SIZE;
    unsigned x, y;
    uint8_t m[8][8];
    if (slot > 1u) return;
    for (y = 0; y < 8; y++)
        for (x = 0; x < 8; x++) m[y][x] = (uint8_t)morton8(x, y);
    memset(tiled, 0, (size_t)w * w);
    for (y = 0; y < N; y++) {
        const unsigned row = w - 1u - y;
        uint8_t *tile = tiled + (row & ~7u) * w;
        const uint8_t *mr = m[row & 7u], *src = &sTexels[slot][y * N];
        for (x = 0; x < N; x++) tile[(x & ~7u) * 8u + mr[x & 7u]] = src[x];
    }
}

void NitroPort_ShadeReset(void)
{
    unsigned i;
    for (i = 0; i < sModelCount; i++) model_free(&sModels[i]);
    sModelCount = sModelNext = 0;
    sCasterCount = 0;
    sCastersMoved = 1;
    sHaveOrigin = 0;
    sHaveWay = 0;
    sShown = -1;
    sDirty = 0;
    list_stop();
}

void NitroPort_ShadeFrame(int32_t x, int32_t z, const int32_t *way)
{
    const float px = (float)x / 4096.0f, pz = (float)z / 4096.0f;
    const int half = NITRO_SHADE_TILES / 2 * 16;
    unsigned i;
    sFrame++;
    sPlayerX = px;
    sPlayerZ = pz;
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
        if (sHaveOrigin) grid_clear(0);
    }
    /* (the player far from the grid's middle: the grid moves, what it
     * had kept moved with it) */
    if (!sHaveOrigin || fabsf(px - (sOriginX + half)) > RECENTRE_TILES * 16 ||
        fabsf(pz - (sOriginZ + half)) > RECENTRE_TILES * 16) {
        const int ox = (int)floorf(px / 16.0f) * 16 - half, oz = (int)floorf(pz / 16.0f) * 16 - half;
        if (sHaveOrigin) {
            const int mx = (int)((ox - sOriginX) / STEP), mz = (int)((oz - sOriginZ) / STEP);
            sOriginX = ox;
            sOriginZ = oz;
            grid_shift(mx, mz);
        } else {
            sOriginX = ox;
            sOriginZ = oz;
            sHaveOrigin = 1;
            grid_clear(1);
        }
    }
    /* (casters gone: their map let go) */
    for (i = 0; i < sCasterCount;) {
        if (sFrame - sCasters[i].seen > CASTER_GONE) {
            const ShadeCaster gone = sCasters[i];
            sCasters[i] = sCasters[--sCasterCount];
            sCastersMoved = 1;
            if (gone.stamped || gone.begun) caster_gone(&gone);
        } else {
            i++;
        }
    }
}

static unsigned caster_hash(int model, float x, float y, float z)
{
    uint32_t h = 2166136261u, b[3];
    memcpy(&b[0], &x, 4);
    memcpy(&b[1], &y, 4);
    memcpy(&b[2], &z, 4);
    h = (h ^ (uint32_t)model) * 16777619u;
    h = (h ^ b[0]) * 16777619u;
    h = (h ^ b[1]) * 16777619u;
    h = (h ^ b[2]) * 16777619u;
    return (h ^ h >> 15) & (CASTER_HASH - 1u);
}

static void caster_index(void)
{
    unsigned i;
    memset(sCasterHash, 0, sizeof(sCasterHash));
    for (i = 0; i < sCasterCount; i++) {
        unsigned h = caster_hash(sCasters[i].model, sCasters[i].x, sCasters[i].y, sCasters[i].z);
        while (sCasterHash[h]) h = (h + 1u) & (CASTER_HASH - 1u);
        sCasterHash[h] = (int16_t)(i + 1u);
    }
    sCastersMoved = 0;
}

/* (a caster seen this frame: kept, or new) */
static int caster_seen(int model, float x, float y, float z)
{
    unsigned h;
    if (sCastersMoved) caster_index();
    for (h = caster_hash(model, x, y, z); sCasterHash[h]; h = (h + 1u) & (CASTER_HASH - 1u)) {
        ShadeCaster *c = &sCasters[sCasterHash[h] - 1];
        if (c->model == model && c->x == x && c->y == y && c->z == z) {
            c->seen = sFrame;
            return 1;
        }
    }
    if (sCasterCount >= CASTERS) return 0;
    sCasters[sCasterCount].model = model;
    sCasters[sCasterCount].x = x;
    sCasters[sCasterCount].y = y;
    sCasters[sCasterCount].z = z;
    sCasters[sCasterCount].seen = sFrame;
    sCasters[sCasterCount].stamped = 0;
    sCasters[sCasterCount].begun = 0;
    sCasterCount++;
    sCasterHash[h] = (int16_t)sCasterCount;
    return 1;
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
    return caster_seen(model, fx, fy, fz);
}

/* (a model's own key for the trees: their checks tell them apart) */
static const char sSolidKey[1];

int NitroPort_ShadeSolid(uint32_t check, const uint8_t *radius, unsigned steps, int32_t x, int32_t y, int32_t z,
                         int32_t scale)
{
    const float k = (float)scale / 4096.0f;
    float rmax = 0.0f;
    unsigned s;
    int model;
    ShadeModel *m;
    if (!sSun || !radius || !steps || scale <= 0) return 0;
    model = model_find(sSolidKey, check, scale, scale, scale);
    if (model == -1) {
        int top = -1;
        model = (int)model_slot();
        m = &sModels[model];
        m->key = sSolidKey;
        m->check = check;
        m->sx = m->sy = m->sz = scale;
        for (s = 0; s < steps; s++)
            if (radius[s]) {
                if (radius[s] / 4.0f * k > rmax) rmax = radius[s] / 4.0f * k;
                top = (int)s;
            }
        if (top < 0) return 0;
        /* (its box: a unit across round its middle; its slices) */
        m->nx = m->nz = 2 * (int)ceilf(rmax);
        m->x0 = m->z0 = -(float)(int)ceilf(rmax);
        m->top = (float)(top + 1) * k;
        m->steps = top + 1;
        m->stepHeight = k;
        m->radius = malloc((size_t)m->steps * sizeof(*m->radius));
        if (!m->radius) return 0;
        for (s = 0; s < (unsigned)m->steps; s++) m->radius[s] = radius[s] / 4.0f * k;
        m->ok = 1;
    } else if (model < 0) {
        return 0;
    }
    return caster_seen(model, (float)x / 4096.0f, (float)y / 4096.0f, (float)z / 4096.0f);
}

/* (a caster within NEAR_TILES of the player either way: done first, and
 * once they're done a list made with them, the rest after (no sooner than
 * NEAR_LIST_FRAMES after the last list): on a 3DS Veilstone's whole map
 * took 1 to 3 seconds, the shadows appearing late, 2026-12-04) */
#define NEAR_TILES 14
#define NEAR_LIST_FRAMES 20
static int sNearDirty;           /* (a caster near the player stamped since the last list) */
static uint32_t sListFrame;      /* (sFrame when the last list was started) */

static int caster_near(const ShadeCaster *c)
{
    return fabsf(c->x - sPlayerX) <= NEAR_TILES * 16 && fabsf(c->z - sPlayerZ) <= NEAR_TILES * 16;
}

static int shade_work(NitroShadeHeight height, void *ctx, uint32_t budget, unsigned *busy)
{
    unsigned i, used = 0, pending = 0, pendingNear = 0;
    int near;
    *busy = 0;
    if (!sSun || !sHaveOrigin) return 0;
    if (sBuild.active) goto list;
    for (near = 1; near >= 0; near--)
        for (i = 0; i < sCasterCount; i++) {
            if (sCasters[i].stamped || caster_near(&sCasters[i]) != near) continue;
            if (used >= budget) {
                pending++;
                pendingNear += (unsigned)near;
                continue;
            }
            used += stamp(&sCasters[i], height, ctx, budget - used);
            if (near) sNearDirty = 1;
            if (!sCasters[i].stamped) {
                pending++;
                pendingNear += (unsigned)near;
            }
        }
    sLines += used;
    *busy = pending != 0;
    if (!sDirty || pendingNear) return 0;
    if (pending && (!sNearDirty || sFrame - sListFrame < NEAR_LIST_FRAMES)) return 0;
    sNearDirty = 0;
    sListFrame = sFrame;
    list_start();
list:
    *busy = 1;
    if (!list_more(used < budget ? budget - used : 0)) return 0;
    NitroPort_Log("[shade] the shade map: %u casters, %u models, %lu work in all, list %u (%u quads, %u words)",
                  sCasterCount, sModelCount, sLines, sListsMade, sQuads, sListWords[sShown]);
    return 1;
}

/* (its time, for the log: NitroPort_ShadeTimes) */
static uint64_t (*sClock)(void);
static uint64_t sWorkTicks, sWorkLongest, sLimit;
static unsigned sWorkCalls;

/* With a time limit, the budget in slices of SLICE work, the clock looked at
 * after each: on a New 3DS 6,000 work took 2 to 16 ms a frame (2026-12-03,
 * Pastoria and Twinleaf), a slice under 1 ms. */
#define SLICE 400u

int NitroPort_ShadeWork(NitroShadeHeight height, void *ctx, uint32_t budget)
{
    const uint64_t t0 = sClock ? sClock() : 0;
    unsigned busy;
    int done;
    if (sClock && sLimit) {
        uint32_t left = budget;
        do {
            const uint32_t slice = left < SLICE ? left : SLICE;
            done = shade_work(height, ctx, slice, &busy);
            left -= slice;
        } while (!done && busy && left && sClock() - t0 < sLimit);
    } else {
        done = shade_work(height, ctx, budget, &busy);
    }
    if (sClock) {
        const uint64_t t = sClock() - t0;
        sWorkTicks += t;
        if (t > sWorkLongest) sWorkLongest = t;
        sWorkCalls++;
    }
    return done;
}

void NitroPort_ShadeSetClock(uint64_t (*clock)(void))
{
    sClock = clock;
}

void NitroPort_ShadeSetLimit(uint64_t ticks)
{
    sLimit = ticks;
}

void NitroPort_ShadeTimes(uint64_t *ticks, uint64_t *longest, unsigned *calls)
{
    if (ticks) *ticks = sWorkTicks;
    if (longest) *longest = sWorkLongest;
    if (calls) *calls = sWorkCalls;
    sWorkTicks = sWorkLongest = 0;
    sWorkCalls = 0;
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

const NitroGx3dPart *NitroPort_ShadeParts(uint32_t *count)
{
    if (!sSun || sShown < 0 || !sListWords[sShown]) {
        if (count) *count = 0;
        return NULL;
    }
    if (count) *count = sPartCount[sShown];
    return sParts[sShown];
}

unsigned NitroPort_ShadeAt(int32_t x, int32_t z)
{
    /* (between the four points round it, each by how near: walking across
     * a shadow's edge, no step from one point to the next) */
    const float fx = ((float)x / 4096.0f - sShownOX) / STEP, fz = ((float)z / 4096.0f - sShownOZ) / STEP;
    const int ix = ifloor(fx), iz = ifloor(fz);
    const float ax = fx - ix, az = fz - iz;
    float v;
    if (!sSun || sShown < 0 || ix < 0 || iz < 0 || ix + 1 >= N || iz + 1 >= N) return 0;
    v = (sShownShade[iz * N + ix] * (1.0f - ax) + sShownShade[iz * N + ix + 1] * ax) * (1.0f - az) +
        (sShownShade[(iz + 1) * N + ix] * (1.0f - ax) + sShownShade[(iz + 1) * N + ix + 1] * ax) * az;
    return (unsigned)(v + 0.5f);
}

uint32_t NitroPort_ShadeDim(unsigned shade)
{
    /* (a full shadow's at midday, in 255ths: a building's walls' in
     * another's shadow, NITRO_GX3D_TAG_WALLS_SHADED's) */
    static const unsigned full[3] = { 155, 160, 183 };
    const int32_t strength = NitroPort_SunStrengthNow();
    uint32_t mul = 0;
    unsigned k;
    if (!shade || strength <= 0) return 0;
    if (shade > 255) shade = 255;
    for (k = 0; k < 3; k++) {
        const unsigned dark = (unsigned)(((255u - full[k]) * (uint32_t)strength + 2048) / 4096) * shade / 255u;
        mul |= (255u - dark) << (8 * k);
    }
    return mul;
}

uint32_t NitroPort_ShadeDimAt(int32_t x, int32_t z)
{
    return NitroPort_ShadeDim(NitroPort_ShadeAt(x, z));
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
