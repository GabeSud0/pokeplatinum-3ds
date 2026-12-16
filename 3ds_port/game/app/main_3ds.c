/*
 * The 3DS program: Pokémon Platinum's own code, run on the 3DS.
 *
 * Needs the player's data pack on the SD card (see the game README):
 *   sdmc:/3ds/pokeplatinum/platinum3ds.pak
 *   sdmc:/3ds/pokeplatinum/manifest.json
 * keeps the game's save in sdmc:/3ds/pokeplatinum/platinum.sav (a raw 512 KB
 * save, as emulators keep them: one can be copied in or out), and writes
 * everything the port logs to sdmc:/3ds/pokeplatinum/log.txt.
 *
 * Screens: the DS's two screens, drawn by the port's 2D renderer
 * (nitro/src/port_render2d.c), in the middle of the 3DS's (the upper one
 * 400x240, the lower one 320x240), from the start: the screens stay black
 * until the game's first frame. The log (the program's status above, the
 * log below) comes up by itself only when something goes wrong (no data
 * pack, the game stuck, a crash, OS_Terminate); every button is the game's.
 *
 * Speed: the New 3DS's faster clock is switched on. The game's own code
 * takes little of a frame; drawing the two screens costs much more. So
 * drawing has threads of its own that work while the game goes on with its
 * next frame (as the DS draws while the game runs): on a New 3DS the screen
 * of engine A (the one with the 3D, whichever screen that is) on core 2 and
 * the other on core 1 (or core 0), otherwise both on core 0.
 * On core 0 they run below the game: the game always comes first and
 * keeps its speed, and a screen that isn't done when the next frame is
 * ready leaves that frame out. The 3D's GPU thread (drawing each 3D frame
 * with the 3DS's GPU) is on core 0 too, below the game, so engine A's
 * drawer has core 2 to itself; while the 3D keeps changing, that screen is
 * drawn once for each new 3D frame. Sound has a thread of its own on core 0,
 * above the game, as it must keep up with the speaker. The DS's geometry
 * engine (vertices, lighting, clipping: most of a 3D frame's work) has a
 * thread on core 1 (of which a program gets a share), so the game keeps
 * its speed, and the music its sync, whatever the 3D costs. Every two
 * seconds a [perf] line in the log says where the time went.
 *
 * Threads: the game runs on a 3DS thread of its own (it becomes NitroSDK's
 * launcher thread, and the SDK's other threads get 3DS threads of their
 * own; nitro/src/port_thread.c). The program's main thread waits until
 * something asks to quit (HOME menu "close", the game stopping, a crash),
 * then shuts down. Meanwhile it watches that frames keep coming: a game
 * waiting for a part of the port that isn't done yet can loop without
 * ever reaching the next frame, and then nothing would answer the HOME
 * button. After a few seconds without a frame it says so in the log, and
 * looks after the HOME menu itself from then on.
 */

#include <3ds.h>
#include <malloc.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "platinum.h"
#include "port_pica.h"
#include <nitro_port_gx3d.h>
#include <nitro_port_lowermenu.h>
#include <nitro_port_options.h>
#include <nitro_port_render2d.h>
#include <nitro_port_speed.h>
#include <nitro_port_wide.h>
#include <nitro_port_wideart.h>

/* ---------------------------------------------------------------- memory
 * libctru's own split of the program's memory (allocateHeaps.c), but for a
 * small amount: half each, the linear heap the GPU reads (the display's
 * buffers and the 3D's textures) as short as the heap the game allocates
 * from. The game takes at most about 13 MB of its heap (logs up to
 * 2026-10-27); the remaster's display, at its smallest, about 14 MB of
 * linear memory and more for the textures. With little memory (the .cia
 * in the 64 MB mode, the Homebrew Launcher opened from the Rosalina menu:
 * about 36 MB left after the program, issue #188) the heap gets 16 MB, the
 * linear heap the rest; with more, as libctru splits it. */
#define HEAP_SMALL_TOTAL (48u << 20)
#define HEAP_SMALL_GAME  (16u << 20)
extern char *fake_heap_start;
extern char *fake_heap_end;
/* (libctru's, allocateHeaps.c: its weak __system_allocateHeaps is this one) */
extern u32 __ctru_heap, __ctru_linear_heap, __ctru_heap_size, __ctru_linear_heap_size;

void __system_allocateHeaps(void)
{
    Handle reslimit = 0;
    s64 maxCommit = 0, currentCommit = 0;
    ResourceLimitType type = RESLIMIT_COMMIT;
    u32 remaining;
    Result rc;

    if (R_FAILED(svcGetResourceLimit(&reslimit, CUR_PROCESS_HANDLE))) {
        svcBreak(USERBREAK_PANIC);
    }
    svcGetResourceLimitLimitValues(&maxCommit, reslimit, &type, 1);
    svcGetResourceLimitCurrentValues(&currentCommit, reslimit, &type, 1);
    svcCloseHandle(reslimit);
    remaining = (u32)(maxCommit - currentCommit) & ~0xFFFu;

    if (remaining < HEAP_SMALL_TOTAL && remaining > HEAP_SMALL_GAME * 2u) {
        __ctru_heap_size = HEAP_SMALL_GAME;
        __ctru_linear_heap_size = remaining - __ctru_heap_size;
    } else {
        /* (libctru's: half each; the heap at most 24 MB while the linear
         * heap's under 32 MB) */
        __ctru_linear_heap_size = (remaining / 2u) & ~0xFFFu;
        __ctru_heap_size = remaining - __ctru_linear_heap_size;
        if (__ctru_heap_size > (24u << 20)) {
            __ctru_heap_size = 24u << 20;
            __ctru_linear_heap_size = remaining - __ctru_heap_size;
            if (__ctru_linear_heap_size > (32u << 20)) {
                __ctru_linear_heap_size = 32u << 20;
                __ctru_heap_size = remaining - __ctru_linear_heap_size;
            }
        }
    }
    rc = svcControlMemory(&__ctru_heap, OS_HEAP_AREA_BEGIN, 0x0, __ctru_heap_size, MEMOP_ALLOC,
                          MEMPERM_READ | MEMPERM_WRITE);
    if (R_FAILED(rc)) {
        svcBreak(USERBREAK_PANIC);
    }
    rc = svcControlMemory(&__ctru_linear_heap, 0x0, 0x0, __ctru_linear_heap_size, MEMOP_ALLOC_LINEAR,
                          MEMPERM_READ | MEMPERM_WRITE);
    if (R_FAILED(rc)) {
        svcBreak(USERBREAK_PANIC);
    }
    mappableInit(OS_MAP_AREA_BEGIN, OS_MAP_AREA_END);
    fake_heap_start = (char *)__ctru_heap;
    fake_heap_end = fake_heap_start + __ctru_heap_size;
}

/* The 2D renderer (nitro_port.h, which can't be included next to 3ds.h). */
void NitroPort_Render2D(int engine, uint16_t *out);
int NitroPort_Render2DIfChanged(int engine, uint16_t *out);
int NitroPort_EngineAOnTop(void);
/* (nitro_port.h) The frame's lines, for an H-blank effect. */
int NitroPort_HBlankLinesOnce(void);
int NitroPort_HBlankLinesDue(void);
int NitroPort_LineRegsActive(void);

/* Audio uses the port's plain-C mixer; it deliberately does not include
 * NitroSDK headers alongside libctru. */
void NitroPort_Log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void NitroPort_SoundRender(int16_t *stereo, size_t frames);
void NitroPort_SoundPumpReplies(void);
/* (nitro_port_fs.h, which needs the SDK's headers) */
void NitroPort_FsReadStats(uint32_t *reads, uint64_t *bytes, uint64_t *micros);
void NitroPort_PakDiskStats(uint32_t *reads, uint64_t *bytes);
void NitroPort_PakCacheBlocks(uint32_t blocks);
uint32_t NitroPort_PakWarmField(void);
/* (nitro_port.h) the save's changes waiting, into its file */
void NitroPort_CardFlush(void);

/* ------------------------------------------- a thread that couldn't start
 * Why, in the log (2026-10-20: one start had every thread after the
 * geometry's fail, the sound system's small one aside, and the game
 * didn't start). libctru's threadCreate takes the thread's stack from
 * malloc's heap and then asks the system for the thread, and says only
 * that it failed: here the heap, a block the size of the stack, the
 * process's threads and memory, and a thread made straight from the
 * system with a stack of its own. At most THREAD_TROUBLE_LINES times. */
#define THREAD_TROUBLE_LINES 8
extern char *fake_heap_end;
static int sThreadTroubles;
static int sThreadProbing;
static u8 sProbeStack[4096] __attribute__((aligned(8)));

/* (no libctru set-up: it only ends) */
static void ProbeThreadMain(void *unused)
{
    (void)unused;
    svcExitThread();
}

static void LogThreadTrouble(const char *what, size_t stack, s32 priority, int core)
{
    struct mallinfo m;
    char *top;
    void *block;
    bool room;
    Handle limit = 0, probe = 0;
    ResourceLimitType names[2] = { RESLIMIT_THREAD, RESLIMIT_COMMIT };
    s64 used[2] = { -1, -1 }, most[2] = { -1, -1 };
    Result direct = -1;
    bool probed = false;

    if (__atomic_fetch_add(&sThreadTroubles, 1, __ATOMIC_RELAXED) >= THREAD_TROUBLE_LINES) {
        return;
    }
    m = mallinfo();
    top = sbrk(0);
    block = memalign(8, stack + 4096);
    room = block != NULL;
    free(block);
    if (R_SUCCEEDED(svcGetResourceLimit(&limit, CUR_PROCESS_HANDLE))) {
        svcGetResourceLimitCurrentValues(used, limit, names, 2);
        svcGetResourceLimitLimitValues(most, limit, names, 2);
        svcCloseHandle(limit);
    }
    /* (one at a time: they share the stack) */
    if (__atomic_exchange_n(&sThreadProbing, 1, __ATOMIC_ACQUIRE) == 0) {
        direct = svcCreateThread(&probe, ProbeThreadMain, 0, (u32 *)(sProbeStack + sizeof(sProbeStack)),
                                 priority, core);
        if (R_SUCCEEDED(direct)) {
            svcWaitSynchronization(probe, U64_MAX);
            svcCloseHandle(probe);
        }
        probed = true;
        __atomic_store_n(&sThreadProbing, 0, __ATOMIC_RELEASE);
    }
    NitroPort_Log("[threads] %s: couldn't start (priority 0x%lx, core %d, %u KB stack). "
                  "Heap: %u KB in use, %u KB taken (%u KB of it free), %ld KB not taken yet; "
                  "a block of the stack's size: %s. The program's threads: %lld of %lld, memory %lld of %lld KB; "
                  "a thread straight from the system: %s (0x%08lx)",
                  what, (unsigned long)priority, core, (unsigned)(stack / 1024u),
                  (unsigned)(m.uordblks / 1024u), (unsigned)(m.arena / 1024u), (unsigned)(m.fordblks / 1024u),
                  (long)((fake_heap_end - top) / 1024),
                  room ? "there" : "none",
                  (long long)used[0], (long long)most[0], (long long)(used[1] / 1024), (long long)(most[1] / 1024),
                  !probed ? "not tried" : R_SUCCEEDED(direct) ? "made" : "refused", (unsigned long)direct);
}

/* threadCreate, and again for up to a second if it fails (in case what's
 * missing comes back: the start above went on with threads refused).
 * When it works the first time, nothing more. */
#define THREAD_TRIES 10
static Thread CreateThreadPatiently(ThreadFunc entry, void *arg, size_t stack, int priority, int core,
                                    bool detached)
{
    Thread t = threadCreate(entry, arg, stack, priority, core, detached);
    int tries;

    for (tries = 1; t == NULL && tries < THREAD_TRIES; tries++) {
        svcSleepThread(100000000LL);
        t = threadCreate(entry, arg, stack, priority, core, detached);
    }
    if (t != NULL && tries > 1) {
        NitroPort_Log("[threads] a thread started on try %d", tries);
    }
    return t;
}

#define AUDIO_FRAMES 512
#define AUDIO_BUFFERS 4
static Thread sSoundThread;
static bool sSoundThreadRunning;
static bool sNdspAvailable;
static int16_t *sSoundSamples;
static ndspWaveBuf sSoundBuf[AUDIO_BUFFERS];
/* Time spent mixing, and sound mixed (in samples), for the [perf] line. */
static volatile u64 sSoundMixTicks;
static volatile u64 sSoundMixSamples;
/* Times the speaker ran out of sound: every buffer had been played by the
 * time the sound thread looked (a click or gap). */
static volatile unsigned sSoundUnderruns;

static void TimedSoundRender(int16_t *stereo, size_t frames)
{
    u64 start = svcGetSystemTick();

    NitroPort_SoundRender(stereo, frames);
    sSoundMixTicks += svcGetSystemTick() - start;
    sSoundMixSamples += frames;
}

static void SoundMain(void *unused)
{
    int16_t silent[AUDIO_FRAMES * 2];
    int i;
    (void)unused;
    while (__atomic_load_n(&sSoundThreadRunning, __ATOMIC_ACQUIRE)) {
        if (sNdspAvailable) {
            static bool started;
            int done = 0;

            for (i = 0; i < AUDIO_BUFFERS; ++i) {
                done += sSoundBuf[i].status == NDSP_WBUF_DONE;
            }
            if (started && done == AUDIO_BUFFERS) {
                sSoundUnderruns++;
            }
            started = true;
            for (i = 0; i < AUDIO_BUFFERS; ++i) {
                ndspWaveBuf *buf = &sSoundBuf[i];
                if (buf->status == NDSP_WBUF_FREE ||
                    buf->status == NDSP_WBUF_DONE) {
                    TimedSoundRender((int16_t *)buf->data_vaddr, AUDIO_FRAMES);
                    DSP_FlushDataCache(buf->data_vaddr, AUDIO_FRAMES * 4);
                    ndspChnWaveBufAdd(0, buf);
                }
            }
            svcSleepThread(1000000LL);
        } else {
            /* Even without dspfirm.cdc, continue driving Nintendo's ARM7
             * sequencer and releasing its commands from real audio time. */
            TimedSoundRender(silent, AUDIO_FRAMES);
            svcSleepThread(15625000LL);
        }
    }
    threadExit(0);
}

static void StartSound(s32 priority)
{
    Result result = ndspInit();
    int i;
    if (R_SUCCEEDED(result)) {
        sSoundSamples = linearAlloc(AUDIO_BUFFERS * AUDIO_FRAMES * 4);
        if (!sSoundSamples) {
            NitroPort_Log("[audio] not enough linear memory for DSP buffers; no output");
            ndspExit();
        } else {
            sNdspAvailable = true;
            ndspSetOutputMode(NDSP_OUTPUT_STEREO);
            ndspChnReset(0);
            ndspChnSetInterp(0, NDSP_INTERP_LINEAR);
            ndspChnSetRate(0, 32768.0f);
            ndspChnSetFormat(0, NDSP_FORMAT_STEREO_PCM16);
            for (i = 0; i < AUDIO_BUFFERS; ++i) {
                memset(&sSoundBuf[i], 0, sizeof(sSoundBuf[i]));
                sSoundBuf[i].data_vaddr = &sSoundSamples[i * AUDIO_FRAMES * 2];
                sSoundBuf[i].nsamples = AUDIO_FRAMES;
            }
            NitroPort_Log("[audio] NDSP stereo initialized at 32768 Hz");
        }
    } else {
        NitroPort_Log("[audio] DSP firmware unavailable (check sdmc:/3ds/dspfirm.cdc); "
                      "running sound driver without speaker output");
    }
    __atomic_store_n(&sSoundThreadRunning, true, __ATOMIC_RELEASE);
    /* On the game's core (0), ahead of the game's threads, as it must keep
     * up with the speaker. (Core 1, the system's, gives a program only a
     * share of its time, and too little: in Azahar sound fell behind.) */
    sSoundThread = CreateThreadPatiently(SoundMain, NULL, 64 * 1024, priority - 2, 0, false);
    if (!sSoundThread) {
        __atomic_store_n(&sSoundThreadRunning, false, __ATOMIC_RELEASE);
        NitroPort_Log("[audio] couldn't start independent audio thread");
        LogThreadTrouble("sound", 64 * 1024, priority - 2, 0);
    }
}

/* Closing (from the HOME menu, or the game stopped): nothing more is drawn,
 * and a crash on the way out ends the program rather than waiting for
 * START on a screen nobody sees. */
static volatile bool sQuitting;
/* A thread that wouldn't stop when the program closed: the program is
 * ended at once then (svcExitProcess), not torn down around it. */
static volatile bool sStopFailed;

static void StopSound(void)
{
    if (sSoundThread) {
        __atomic_store_n(&sSoundThreadRunning, false, __ATOMIC_RELEASE);
        if (R_SUCCEEDED(threadJoin(sSoundThread, 1000000000ULL))) {
            threadFree(sSoundThread);
        } else {
            /* (still in the mixer: no ndspExit under it) */
            sStopFailed = true;
            sSoundThread = NULL;
            NitroPort_Log("[quit] the sound thread didn't stop");
            return;
        }
        sSoundThread = NULL;
    }
    if (sNdspAvailable) {
        ndspChnWaveBufClear(0);
        ndspExit();
        linearFree(sSoundSamples);
        sNdspAvailable = false;
        sSoundSamples = NULL;
    }
}

/* ------------------------------------------------------------ the display */
/* Two ways of showing the game's screens (docs/REMASTER.md):
 *  - the classic one: the 2D renderer draws each screen whole, 256x192,
 *    with the 3D (drawn by the GPU, read back) composited in, and the
 *    drawing thread copies it into the middle of the 3DS's screen;
 *  - the remaster (the default on a New 3DS): the GPU puts each screen
 *    together (port_compose_pica.c) from the 2D layers behind and in front
 *    of the 3D, upscaled with a pixel-art filter, with the 3D drawn
 *    straight into the screen at its resolution, over the upper screen's
 *    whole width, and with depth from the 3D slider. The display thread
 *    (below) composes a frame whenever something changed.
 * sdmc:/3ds/pokeplatinum/remaster.txt chooses (ReadRemasterConfig). */
static bool sRemaster;
static ComposeConfig sCompose;
/* 60 frames a second in the field (remaster.txt fps60, on by default): an
 * in-between scene shown before each scene (port_gx3d.c's
 * NitroPort_Gx3dMidOf; GpuComposeLoop). */
static volatile bool sFps60 = true;
static volatile bool sComposing;      /* the display thread is inside a frame */
static u32 sComposeAttempt;           /* changes on every entry, for the watchdog */
static volatile bool sComposeForce;   /* draw everything again (back from the log) */
/* The HOME menu (or another applet) has the screens and the GPU: nothing
 * may draw (OnAptEvent). Shared by both display paths. */
static volatile bool sSuspended;

#define REMASTER_PATH "sdmc:/3ds/pokeplatinum/remaster.txt"

/* remaster.txt: a setting a line, "name value": remaster on/off, wide
 * on/off, filter sharp/nearest/smooth/scale2x (on: sharp, off: nearest),
 * stereo on/off/<strength, e.g. 0.02>, convergence <distance> (0: from
 * each scene), edges on/off/pruned/drawn (off by default; on: the
 * outlines with the slider down; pruned: each outline pass only the
 * polygons it needs, worked out on the CPU: slower on a 3DS, October
 * 2026; drawn: the left and right moved passes drawn, not copied),
 * edges3d on/off (the outlines with the 3D slider up too, while they
 * fit; off by default), fps60 on/off (60 frames a second in the field, in-
 * between scenes; on by default), smooth3d on/stereo/off (the upper screen drawn at twice the
 * resolution and scaled down: always, the default; with the slider up
 * only; never), flip on/off, filter3d
 * nearest/smooth/sharp/xbrz/xbrz-smooth, shadows on/off, grade on/off,
 * sun clock/<elevation>,<azimuth> (degrees). */
static void ReadRemasterConfig(bool new3ds)
{
    FILE *f = fopen(REMASTER_PATH, "r");
    char line[64];

    sRemaster = new3ds;
    memset(&sCompose, 0, sizeof(sCompose));
    sCompose.wide = 1;
    sCompose.filter = COMPOSE_FILTER_SHARP;
    sCompose.stereo = 1;
    sCompose.stereoStrength = 0.02f;
    sCompose.convergence = 0.0f;
    /* No outlines (the DS's edge marking round the 3D), slider up or down
     * (2026-10-20): on the bigger screen they get in the picture's way,
     * and with the slider down they took 8-9 ms of a frame's GPU time, the
     * frame mostly at 30 a second for it. `edges on` draws them again with
     * the slider down (`edges3d on` with it up too, while they fit:
     * port_compose_pica.c auto_outlines; for each eye they cost 7-16 ms an
     * eye). */
    sCompose.edges = 0;
    sCompose.edges3d = 0;
    sFps60 = true;
    /* The upper screen drawn 2x2 and scaled down, slider up or down: no
     * jagged edges, in the time the outlines took. */
    sCompose.smooth3d = 2;
    sCompose.flipV = 0;
    /* The 3D's textures as the DS's, nearest: made like the 2D (each texel
     * 2x2, then bilinear) the GPU took two to three times as long (the
     * overworld 30-70 ms a frame), the cache of converted textures (four
     * times the memory) kept throwing out the scene's own, and polygons'
     * edges showed lines where the filter took in texels beside them (the
     * opening's mountains). 2026-10-15. */
    sCompose.filter3d = 0;
    /* The look (sun shadows, the colour grade): off until it's been seen
     * on a 3DS. The sun by the clock. */
    sCompose.shadows = 0;
    sCompose.shadowDebug = 0;
    sCompose.grade = 0;
    sCompose.sunFixed = 0;
    sCompose.sunElevation = 55.0f;
    sCompose.sunAzimuth = 32.0f;
    if (f == NULL) {
        return;
    }
    while (fgets(line, sizeof(line), f) != NULL) {
        char name[16], value[32];

        if (sscanf(line, "%15s %31s", name, value) != 2) {
            continue;
        }
        {
            bool on = strcmp(value, "on") == 0 || strcmp(value, "yes") == 0 || strcmp(value, "1") == 0;
            bool off = strcmp(value, "off") == 0 || strcmp(value, "no") == 0 || strcmp(value, "0") == 0;

            if (strcmp(name, "remaster") == 0) {
                sRemaster = on;
            } else if (strcmp(name, "wide") == 0) {
                sCompose.wide = !off;
            } else if (strcmp(name, "filter") == 0) {
                if (strcmp(value, "nearest") == 0 || off) {
                    sCompose.filter = COMPOSE_FILTER_NEAREST;
                } else if (strcmp(value, "smooth") == 0 || strcmp(value, "bilinear") == 0) {
                    sCompose.filter = COMPOSE_FILTER_SMOOTH;
                } else if (strcmp(value, "scale2x") == 0) {
                    sCompose.filter = COMPOSE_FILTER_SCALE2X;
                } else {
                    sCompose.filter = COMPOSE_FILTER_SHARP;
                }
            } else if (strcmp(name, "stereo") == 0) {
                sCompose.stereo = !off;
                if (!on && !off) {
                    sCompose.stereoStrength = (float)atof(value);
                    sCompose.stereo = sCompose.stereoStrength > 0.0f;
                }
            } else if (strcmp(name, "convergence") == 0) {
                sCompose.convergence = (float)atof(value);
            } else if (strcmp(name, "edges") == 0) {
                sCompose.edges = off                             ? 0
                                 : strcmp(value, "pruned") == 0 ? 2
                                 : strcmp(value, "drawn") == 0  ? 3
                                                                : 1;
            } else if (strcmp(name, "smooth3d") == 0) {
                sCompose.smooth3d = off                                                          ? 0
                                    : strcmp(value, "stereo") == 0 || strcmp(value, "3d") == 0 ? 1
                                                                                               : 2;
            } else if (strcmp(name, "fps60") == 0) {
                sFps60 = !off;
            } else if (strcmp(name, "edges3d") == 0) {
                sCompose.edges3d = on || strcmp(value, "full") == 0;
            } else if (strcmp(name, "flip") == 0) {
                sCompose.flipV = on;
            } else if (strcmp(name, "shadows") == 0) {
                sCompose.shadows = on;
            } else if (strcmp(name, "shadowdebug") == 0) {
                sCompose.shadowDebug = on;
            } else if (strcmp(name, "grade") == 0) {
                sCompose.grade = on;
            } else if (strcmp(name, "sun") == 0) {
                float e, a;
                sCompose.sunFixed = 0;
                if (sscanf(value, "%f,%f", &e, &a) == 2) {
                    sCompose.sunFixed = 1;
                    sCompose.sunElevation = e;
                    sCompose.sunAzimuth = a;
                }
            } else if (strcmp(name, "filter3d") == 0) {
                sCompose.filter3d = strcmp(value, "xbrz-smooth") == 0 ? 4
                                    : strcmp(value, "xbrz") == 0 ? 3
                                    : strcmp(value, "sharp") == 0 ? 2
                                    : (strcmp(value, "smooth") == 0 || strcmp(value, "bilinear") == 0) ? 1 : 0;
            }
        }
    }
    fclose(f);
}

/* -------------------------------------------------------------- 3D worker */
static void CatchCrashes(void); /* crash handler is defined below */
/* The PICA backend and all citro3d commands run on one dedicated thread.
 * Neither the game nor the 2D screen drawers wait for GPU completion. In
 * the remaster it's the display thread too: it composes the screens. */
static void DrawersImageHandedOver(void); /* (the drawing threads are below) */
static Thread sGpuThread;
static LightEvent sGpuWake, sGpuStarted;
static volatile bool sGpuRunning, sGpuWakeReady;
static int sGpuCore;
static volatile u64 sGpuTicks;
static volatile unsigned sGpuScenes, sGpuTriangles, sGpuDroppedTriangles;
static volatile bool sAOnTop;    /* engine A on the upper screen, this frame */
static volatile bool sShowLog = false;     /* the log instead of the game */
static volatile bool sScreensDirty = true; /* redraw the borders / consoles */

/* Override the port's weak callback to notify, not copy, each SWAP scene. */
void NitroPort_Gx3dScenePublished(void)
{
    if(__atomic_load_n(&sGpuWakeReady,__ATOMIC_ACQUIRE))
        LightEvent_Signal(&sGpuWake);
}
/* The game's time for a 3D scene (at its SWAP) and a 2D picture (when
 * the drawers read it): the V-blank count. The compositor pairs them and
 * shows each frame at its time. */
uint32_t NitroPort_Gx3dStamp(void)
{
    return NitroPort_ComposeVBlanks();
}
/* (the remaster) The V-blank thread: each V-blank, the frames due go onto
 * the LCD (NitroPort_ComposeVBlank), and the display thread is woken (it
 * may have a frame to draw now that a framebuffer is free). A thread of
 * its own rather than libctru's V-blank callback: citro3d takes that
 * callback back whenever the program comes back from the HOME menu. */
static Thread sVBlankThread;
static volatile bool sVBlankRunning;
/* The display thread and the V-blanks, for the pacing faster than 1x
 * (nitro_port_speed.h). sVBlankTick: when the last V-blank came (the
 * clock's low half). sComposeHandled: the V-blank count at the last wake
 * the display thread is done with (composed, or nothing to compose).
 * sComposeLate: frames that took as many V-blanks as there are from one
 * composed frame to the next, or more (NoteComposed), and V-blanks that
 * came with the display thread not done with any wake for longer than
 * that (the game's thread, above it on its core, never let it).
 * sComposeSpan: the longest time from a frame's V-blank to the frame
 * composed, since the game's thread last took it (NoteSpeed). */
static u32 sVBlankTick, sComposeHandled, sComposeLate, sComposeSpan;
static void VBlankMain(void *unused)
{
    (void)unused;
    while(__atomic_load_n(&sVBlankRunning,__ATOMIC_ACQUIRE)){
        gspWaitForVBlank();
        /* (stopped while waiting: the buffers may be going) */
        if(!__atomic_load_n(&sVBlankRunning,__ATOMIC_ACQUIRE))break;
        NitroPort_ComposeVBlank();
        __atomic_store_n(&sVBlankTick,(u32)svcGetSystemTick(),__ATOMIC_RELEASE);
        if((int32_t)(NitroPort_ComposeVBlanks()-1u-__atomic_load_n(&sComposeHandled,__ATOMIC_ACQUIRE))>
           NitroPort_SpeedComposeEvery())
            __atomic_fetch_add(&sComposeLate,1u,__ATOMIC_RELAXED);
        if(__atomic_load_n(&sGpuWakeReady,__ATOMIC_ACQUIRE))
            LightEvent_Signal(&sGpuWake);
    }
    threadExit(0);
}
static void StartVBlankThread(s32 priority)
{
    __atomic_store_n(&sVBlankRunning,true,__ATOMIC_RELEASE);
    /* Core 0, above everything else there: it does almost nothing, at once. */
    sVBlankThread=CreateThreadPatiently(VBlankMain,NULL,16*1024,priority-3,0,false);
    if(!sVBlankThread){
        __atomic_store_n(&sVBlankRunning,false,__ATOMIC_RELEASE);
        NitroPort_Log("[compose] couldn't start the V-blank thread");
        LogThreadTrouble("V-blank",16*1024,priority-3,0);
    }
}
static void StopVBlankThread(void)
{
    if(!sVBlankThread)return;
    __atomic_store_n(&sVBlankRunning,false,__ATOMIC_RELEASE);
    if(R_SUCCEEDED(threadJoin(sVBlankThread,1000000000ULL)))threadFree(sVBlankThread);
    else sStopFailed=true;
    sVBlankThread=NULL;
}
/* The classic path: each scene drawn to an image as it comes. */
static void GpuClassicLoop(void)
{
    uint32_t seen=0;
    while(__atomic_load_n(&sGpuRunning,__ATOMIC_ACQUIRE)){
        const NitroGx3dScene *scene;
        LightEvent_Wait(&sGpuWake);
        if(!__atomic_load_n(&sGpuRunning,__ATOMIC_ACQUIRE))break;
        for(;;){
            u64 start;
            unsigned dropped=0;
            int drawn;
            /* Busy first, then the check (OnAptEvent: suspended first,
             * then waits for not busy): never drawing while suspended. */
            __atomic_fetch_add(&sComposeAttempt,1u,__ATOMIC_RELAXED);
            __atomic_store_n(&sComposing,true,__ATOMIC_SEQ_CST);
            if(__atomic_load_n(&sSuspended,__ATOMIC_SEQ_CST)||
               (scene=NitroPort_Gx3dAcquireScene(&seen))==NULL){
                __atomic_store_n(&sComposing,false,__ATOMIC_RELEASE);
                break;
            }
            start=svcGetSystemTick();
            drawn=NitroPort_PicaRender(scene,&dropped);
            NitroPort_Gx3dReleaseScene(scene);
            __atomic_store_n(&sComposing,false,__ATOMIC_RELEASE);
            if(drawn>=0)DrawersImageHandedOver();
            sGpuTicks += svcGetSystemTick()-start; /* sole writer, as with audio */
            __atomic_fetch_add(&sGpuScenes,1u,__ATOMIC_RELAXED);
            if(drawn>=0)__atomic_fetch_add(&sGpuTriangles,
                                          (unsigned)drawn,__ATOMIC_RELAXED);
            __atomic_fetch_add(&sGpuDroppedTriangles,dropped,__ATOMIC_RELAXED);
            if(!__atomic_load_n(&sGpuRunning,__ATOMIC_ACQUIRE))break;
        }
    }
}
/* Faster than 1x (the options page's SPEED) the screens are composed every
 * other V-blank everywhere, 30 frames a second in a cave as in a town
 * (every one where it fit was tried first: the steps between 60 and 30
 * were felt as dips, 2026-11-10), every third while frames take over two
 * (NitroPort_SpeedComposeEvery).
 * The display thread is on the game's core, below it, and at 4x the game
 * runs four of its frames a V-blank: in the field outdoors the two didn't
 * fit, the game waited for the frame, and its speed went up and down
 * between 4x and about 2x (82 to 240 frames a second in a log of
 * 2026-11-05: "fast, then slow, then fast"). The rate was first taken from
 * how long the frame before took to compose (over 7 ms: every other
 * V-blank; over 14: every third), which kept the game's speed but put
 * towns at 20 frames a second, of scenes picked unevenly, the time being
 * mostly the game's own (Sandgem, a log of 2026-11-10). Now the field's
 * frames that aren't shown don't make their scene, so there's less of the
 * game to fit; the rate goes down when frames do come late (sComposeLate)
 * and up again when they're composed early enough for the rate above,
 * NitroPort_SpeedNote (the game's thread, at each halt shown). At 1x as
 * before.
 *
 * A frame is late when it isn't composed by the V-blank the next one is
 * due: at every other V-blank it has two. (The first version counted a
 * frame late that ran over a single V-blank at any rate, and took the next
 * frame's turn from when the last was finished, not begun: a town's
 * frame, 8-10 ms of building after the game's own 5-7 and often a wait
 * for the GPU's frame before, went over at every other V-blank too, so
 * the rate fell to every third and then swung between the two every few
 * seconds, a log of 2026-11-10: "very jumpy".) */
static int SpeedHalves(void);
static uint32_t sComposedAt;      /* (the V-blank count at the wake the last frame was composed from) */
/* A frame composed, from the wake at V-blank count wokenAt, that V-blank
 * at wokenTick. */
static void NoteComposed(uint32_t wokenAt,u32 wokenTick)
{
    u32 span=(u32)svcGetSystemTick()-wokenTick;
    sComposedAt=wokenAt;
    if((int32_t)(NitroPort_ComposeVBlanks()-wokenAt)>=NitroPort_SpeedComposeEvery())
        __atomic_fetch_add(&sComposeLate,1u,__ATOMIC_RELAXED);
    if(span>__atomic_load_n(&sComposeSpan,__ATOMIC_RELAXED))
        __atomic_store_n(&sComposeSpan,span,__ATOMIC_RELAXED);
}
/* (the field at 30 a second, NitroPort_Field30: every other V-blank at
 * least, at 1x too) */
static int ComposeEvery(void)
{
    int every=NitroPort_SpeedComposeEvery();
    return NitroPort_Field30() && every<2 ? 2 : every;
}
static bool ComposeWaits(void)
{
    return (SpeedHalves()>2 || NitroPort_Field30()) && !__atomic_load_n(&sComposeForce,__ATOMIC_ACQUIRE) &&
           (int32_t)(NitroPort_ComposeVBlanks()-sComposedAt)<ComposeEvery();
}
/* The remaster: the newest scene is kept (drawn again whenever the
 * screen is composed again) until a newer one is out; a frame is composed
 * when something changed and the framebuffer is free. */
static void GpuComposeLoop(void)
{
    const NitroGx3dScene *scene=NULL,*mid=NULL;
    bool fadesMid=false;   /* (mid is the scene: NitroPort_ComposeFrame's mid 2) */
    uint32_t seen=0;
    /* The scene's own frame is done with: drawn on the 3D's screen, or
     * nothing to draw (no 3D shown); else (waiting for its 2D, or for an
     * LCD framebuffer) it's drawn at a later wake, before any newer scene
     * takes its place (every scene shows: with 3 framebuffers and the lag
     * at 4, the in-between scenes got them and the scenes were released
     * undrawn, 2026-10-20). */
    bool sceneDone=true;
    uint32_t wokenAt=NitroPort_ComposeVBlanks();
    u32 wokenTick=(u32)svcGetSystemTick();
    while(__atomic_load_n(&sGpuRunning,__ATOMIC_ACQUIRE)){
        bool force,aOnTop;
        int bit,noBuf;
        /* (done with the wake before, however it ended: the V-blank thread
         * counts the V-blanks that come before this, sComposeLate) */
        __atomic_store_n(&sComposeHandled,wokenAt,__ATOMIC_RELEASE);
        LightEvent_Wait(&sGpuWake);
        if(!__atomic_load_n(&sGpuRunning,__ATOMIC_ACQUIRE))break;
        wokenAt=NitroPort_ComposeVBlanks();
        wokenTick=__atomic_load_n(&sVBlankTick,__ATOMIC_ACQUIRE);
        /* (which screen the 3D's is, once for this wake: the game's thread
         * sets it) */
        aOnTop=sAOnTop;
        bit=aOnTop?COMPOSE_DRAWN_UPPER:COMPOSE_DRAWN_LOWER;
        noBuf=aOnTop?COMPOSE_NO_BUFFER_UPPER:COMPOSE_NO_BUFFER_LOWER;
        if(ComposeWaits())continue;   /* (faster than 1x, after a long one: ComposeWaits) */
        if(scene==NULL || NitroPort_Gx3dNewerScene(seen)){
            const NitroGx3dScene *next;
            /* (no in-between frames with the field at 30: NitroPort_Field30) */
            bool fps60=sFps60 && !NitroPort_Field30();
            if(scene && !sceneDone){
                /* Still waiting (for its 2D, or a framebuffer): drawn now,
                 * with the 2D there is, before the newer one (not
                 * overtaken; not its in-between scene: late already). No
                 * framebuffer yet: kept till the next V-blank frees one. */
                int r=0;
                __atomic_fetch_add(&sComposeAttempt,1u,__ATOMIC_RELAXED);
                __atomic_store_n(&sComposing,true,__ATOMIC_SEQ_CST);
                if(!sShowLog && !sScreensDirty && !__atomic_load_n(&sSuspended,__ATOMIC_SEQ_CST)){
                    u64 start=svcGetSystemTick();
                    r=NitroPort_ComposeFrame(scene,seen,aOnTop,osGet3DSliderState(),false,1,0);
                    sGpuTicks+=svcGetSystemTick()-start;
                    if(r&(COMPOSE_DRAWN_UPPER|COMPOSE_DRAWN_LOWER))NoteComposed(wokenAt,wokenTick);
                }
                __atomic_store_n(&sComposing,false,__ATOMIC_RELEASE);
                if(!(r&bit) && (r&noBuf) && NitroPort_Gx3dNewerScenes(seen)<2u){
                    continue;   /* (one newer scene waits for it; two: it's skipped) */
                }
            }
            if(scene){NitroPort_Gx3dReleaseScene(scene);scene=NULL;}
            mid=NULL;
            sceneDone=true;
            next=NitroPort_Gx3dAcquireScene(&seen);
            if(next){
                scene=next;
                sceneDone=false;
                /* 60 frames a second: its in-between scene first, a V-blank
                 * before it (while frames fit: NitroPort_ComposeWantsMid). */
                if(fps60)mid=NitroPort_Gx3dMidOf(scene);
                /* (none: an in-between frame for the 2D's fades alone, with
                 * the scene's 3D, if one changed: walking out of a
                 * building, the map's first scenes have none, and its band
                 * opened 30 times a second) */
                fadesMid=fps60 && mid==NULL;
                if(fadesMid)mid=scene;
                __atomic_fetch_add(&sGpuScenes,1u,__ATOMIC_RELAXED);
                __atomic_fetch_add(&sGpuTriangles,scene->count,__ATOMIC_RELAXED);
                __atomic_fetch_add(&sGpuDroppedTriangles,scene->dropped,__ATOMIC_RELAXED);
            }
        }
        /* Not while the log has the screens (WaitForDrawing, which the
         * switch to the log waits on, sees sComposing first). */
        __atomic_fetch_add(&sComposeAttempt,1u,__ATOMIC_RELAXED);
        __atomic_store_n(&sComposing,true,__ATOMIC_SEQ_CST);
        if(sShowLog||sScreensDirty||__atomic_load_n(&sSuspended,__ATOMIC_SEQ_CST)){
            __atomic_store_n(&sComposing,false,__ATOMIC_RELEASE);
            continue;
        }
        force=__atomic_exchange_n(&sComposeForce,false,__ATOMIC_ACQ_REL);
        {
            u64 start=svcGetSystemTick();
            if(mid && !force){
                if(!NitroPort_ComposeWantsMid(osGet3DSliderState(),aOnTop)){
                    mid=NULL;
                }else{
                    /* (drawn on the 3D's screen: done, its scene next;
                     * waiting for its 2D or a framebuffer: the next
                     * V-blank, still before its scene, unless its V-blank
                     * has come; not drawn otherwise (no 3D shown): left
                     * out) */
                    int r=NitroPort_ComposeFrame(mid,seen,aOnTop,osGet3DSliderState(),false,0,fadesMid?2:1);
                    if((r&bit) || (r&COMPOSE_MID_LATE) ||
                       (!(r&noBuf) && !NitroPort_ComposeSceneWaiting(seen)))mid=NULL;
                }
            }
            if(mid==NULL || force){
                int r;
                mid=NULL;
                if(scene && sceneDone){
                    /* (a battle's start: the scenes after it left out as the
                     * same, this one stands for the newest of them: their
                     * frame's 2D, brightness and scrolls go with it, not the
                     * frame it was made in. Else the screen kept that
                     * frame's picture while the field stood still: the
                     * flashes before the slices stuck dark or were missed,
                     * and the slices stood still, a log of 2026-11-04. Once
                     * the frame it stands for now is drawn: each in turn,
                     * its own frame first; then a new 3D frame to the
                     * compositor, at its time, with its 2D and its note) */
                    uint32_t st,sq;
                    if(NitroPort_Gx3dSameAs(seen,&st,&sq) && (int32_t)(sq-scene->swap_seq)>0){
                        NitroGx3dScene *same=(NitroGx3dScene *)scene;
                        same->stamp=st;
                        same->swap_seq=sq;
                        same->stamp_before=st;
                        same->swap_seq_before=sq;
                    }
                }
                r=NitroPort_ComposeFrame(scene,seen,aOnTop,osGet3DSliderState(),force,0,0);
                sceneDone=scene==NULL || (r&bit) || (!(r&noBuf) && !NitroPort_ComposeSceneWaiting(seen));
                if(r&(COMPOSE_DRAWN_UPPER|COMPOSE_DRAWN_LOWER))NoteComposed(wokenAt,wokenTick);
            }
            __atomic_store_n(&sComposing,false,__ATOMIC_RELEASE);
            sGpuTicks+=svcGetSystemTick()-start;
        }
    }
    if(scene)NitroPort_Gx3dReleaseScene(scene);
}
static void GpuMain(void *unused)
{
    (void)unused;
    CatchCrashes();
    if(!NitroPort_PicaInit()){
        NitroPort_Log("[gx3d] citro3d init failed; 3D BG0 stays empty");
        sRemaster=false;
        LightEvent_Signal(&sGpuStarted);
        threadExit(0);
    }
    if(sRemaster){
        if(!NitroPort_ComposeInit(&sCompose)){
            NitroPort_Log("[compose] couldn't set the GPU display up: the classic display instead");
            NitroPort_SetPixelField(0);   /* (the DS's picture, as it is) */
            NitroPort_PicaTextureFilter(0);   /* (the classic image: the DS's texels) */
            NitroPort_PicaLook(0, 0, 0, 0.0f, 0.0f);
            sRemaster=false;
        }else{
            s32 priority=0x30;
            svcGetThreadPriority(&priority,CUR_THREAD_HANDLE);
            StartVBlankThread(priority-1);   /* (this thread is the game's priority + 1) */
            /* (the geometry thread makes the in-between scenes from its
             * next SWAP_BUFFERS on) */
            NitroPort_Gx3dSetInterpolation(sFps60);
        }
    }
    LightEvent_Signal(&sGpuStarted);
    if(sRemaster)GpuComposeLoop();
    else GpuClassicLoop();
    if(sRemaster){
        StopVBlankThread();
        NitroPort_ComposeExit();
    }
    NitroPort_PicaExit();
    threadExit(0);
}
static void StartGpu(s32 priority,bool new3ds)
{
    (void)new3ds;
    sGpuCore=0;
    LightEvent_Init(&sGpuWake,RESET_ONESHOT);
    LightEvent_Init(&sGpuStarted,RESET_ONESHOT);
    __atomic_store_n(&sGpuRunning,true,__ATOMIC_RELEASE);
    __atomic_store_n(&sGpuWakeReady,true,__ATOMIC_RELEASE);
    /* Core 0, below the game (which needs little of it now the geometry
     * has a thread of its own) and, on a New 3DS, above engine B's drawer
     * there. Not core 2: engine A's drawer, whose screen shows the 3D,
     * needs all of it, and shared with this it fell behind the 3D (fewer,
     * uneven 3D frames: a camera pan jittered). */
    sGpuThread=CreateThreadPatiently(GpuMain,NULL,128*1024,priority+1,sGpuCore,false);
    if(!sGpuThread){
        __atomic_store_n(&sGpuWakeReady,false,__ATOMIC_RELEASE);
        __atomic_store_n(&sGpuRunning,false,__ATOMIC_RELEASE);
        sRemaster=false;
        NitroPort_Log("[gx3d] couldn't start 3D worker thread");
        LogThreadTrouble("display",128*1024,priority+1,sGpuCore);
        return;
    }
    /* Until it's set up: whether the remaster display is on decides how
     * the drawing threads work. */
    LightEvent_Wait(&sGpuStarted);
}
static void StopGpu(void)
{
    if(!sGpuThread)return;
    __atomic_store_n(&sGpuRunning,false,__ATOMIC_RELEASE);
    LightEvent_Signal(&sGpuWake);
    /* (At most 2 seconds: a thread stuck on the GPU mustn't keep the
     * program from closing. Left running then; quitting ends it.) */
    if(R_SUCCEEDED(threadJoin(sGpuThread,2000000000ULL))){
        threadFree(sGpuThread);
    }else{
        sStopFailed=true;
        NitroPort_Log("[gx3d] the 3D thread didn't stop: quitting without it");
    }
    sGpuThread=NULL;
    __atomic_store_n(&sGpuWakeReady,false,__ATOMIC_RELEASE);
}

#define DATA_DIR      "sdmc:/3ds/pokeplatinum"
#define PAK_PATH      DATA_DIR "/platinum3ds.pak"
#define MANIFEST_PATH DATA_DIR "/manifest.json"
#define LOG_PATH      DATA_DIR "/log.txt"
/* The session before's log, kept as the game starts again: a log asked for
 * after a test is often sent once the game's been started again, and
 * log.txt then holds only the new start (2026-11-06: the Cycling Road ride's
 * and Route 207's log written over by a 46-second session). */
#define LOG_PREV_PATH DATA_DIR "/log_prev.txt"
#define SAVE_PATH     DATA_DIR "/platinum.sav"
/* The options page's settings (nitro_port_options.h). */
#define OPTIONS_PATH  DATA_DIR "/options.txt"
/* A setting changed on the options page (the game's thread): the ones
 * applied while the game runs. (60 FPS: from the next frame, StepFrame's
 * NitroPort_Gx3dSetInterpolation; smooth 3D: the compositor's next.) */
static void OnOptionChanged(int id, int value)
{
    if (id == NITRO_OPT_FPS60) {
        sFps60 = value != 0;
    } else if (id == NITRO_OPT_SMOOTH3D && sRemaster) {
        NitroPort_ComposeSetSmooth3d(value);
    } else if (id == NITRO_OPT_PIXEL_FIELD) {
        NitroPort_SetPixelField(sRemaster && sCompose.wide && value != 0);
    }
}

/* The options page's settings: remaster.txt's 60 FPS and smooth 3D their
 * defaults, the file's (written by the page) over them. */
static void ReadOptions(void)
{
    NitroPort_OptionSetDefault(NITRO_OPT_FPS60, sFps60);
    NitroPort_OptionSetDefault(NITRO_OPT_SMOOTH3D, sCompose.smooth3d);
    NitroPort_OptionsLoad(OPTIONS_PATH);
    sFps60 = NitroPort_Option(NITRO_OPT_FPS60) != 0;
    sCompose.smooth3d = NitroPort_Option(NITRO_OPT_SMOOTH3D);
    /* (the field at the DS's pixel size: with the remaster's wider screen) */
    NitroPort_SetPixelField(sRemaster && sCompose.wide && NitroPort_Option(NITRO_OPT_PIXEL_FIELD) != 0);
    NitroPort_OptionsSetListener(OnOptionChanged);
}

/* Hand-drawn pictures for the wide upper screen, and captures for drawing
 * them (docs/WIDE_ART.md). */
#define WIDE_ART_DIR  DATA_DIR "/wide"
/* Optional, for trying where the geometry goes: "core 2" (the default on
 * a New 3DS), "core 1" (with the lower screen's drawing: the layout before
 * October 2026), or "off" (the game's own thread). */
#define GEOMETRY_PATH DATA_DIR "/geometry.txt"

/* ------------------------------------------------------ geometry thread */
/* The DS geometry engine (vertices, lighting, clipping: most of a 3D
 * frame's work) on a core of its own, so the game's thread, and with it
 * the game's speed against the music, doesn't carry it. On a New 3DS core
 * 2, above engine A's drawer there (StartGeometryOn: the drawer can wait
 * for it, the geometry can't). Core 1 is the system's: a
 * program gets a share of it (APT_SetAppCpuTimeLimit), 30% in practice,
 * and there the geometry took 18-30 ms a scene, left out 3-10 scenes a
 * second, and the intro's flyover panned in uneven jumps (log of
 * 2026-10-14). On an Old 3DS (no core 2) core 1 it is. When it falls
 * behind, scenes are left out rather than the game slowed (port_gx3d.c). */
static Thread sGeoThread;
static LightEvent sGeoWorkerEvent, sGeoProducerEvent;
static volatile int sGeoRunning;
static int sGeoCore = -1;
static u32 sGeoCpuLimit;

static void GeoWaitWorker(void *unused) { (void)unused; LightEvent_Wait(&sGeoWorkerEvent); }
static void GeoWakeWorker(void *unused) { (void)unused; LightEvent_Signal(&sGeoWorkerEvent); }
static void GeoWaitProducer(void *unused) { (void)unused; LightEvent_Wait(&sGeoProducerEvent); }
static void GeoWakeProducer(void *unused) { (void)unused; LightEvent_Signal(&sGeoProducerEvent); }
static uint64_t GeoTicks(void *unused) { (void)unused; return svcGetSystemTick(); }

static void GeoMain(void *unused)
{
    (void)unused;
    CatchCrashes();
    NitroPort_Gx3dThreadMain(&sGeoRunning);
    threadExit(0);
}

static void GeometryOps(void)
{
    NitroGx3dThreadOps ops;

    memset(&ops, 0, sizeof(ops));
    ops.wait_worker = GeoWaitWorker;
    ops.wake_worker = GeoWakeWorker;
    ops.wait_producer = GeoWaitProducer;
    ops.wake_producer = GeoWakeProducer;
    ops.ticks = GeoTicks;
    LightEvent_Init(&sGeoWorkerEvent, RESET_ONESHOT);
    LightEvent_Init(&sGeoProducerEvent, RESET_ONESHOT);
    sGeoRunning = 1;
    /* Before the thread runs: it needs the ops. Nothing has been drawn yet,
     * so if it can't start, the engine goes back to the game's thread. */
    NitroPort_Gx3dStartThread(&ops);
}

/* Core 2 (New 3DS), above engine A's drawer there: the geometry has a
 * scene to finish every 2 V-blanks or it's left out, the drawer only
 * pictures to hand over when it can. Below it, with the upper screen's 2D
 * changing every frame (text, the HM cut-in: 11-14 ms a picture), the
 * geometry left out 6-10 scenes a second and the field dropped to 48-52
 * frames a second (a log of 2026-10-30); together they take about 3/4 of
 * the core. But for the drawer's reading of the game's display state
 * (StartDrawers), which the game waits for: that's above it. */
static void StartGeometryOn(s32 priority, int core)
{
    GeometryOps();
    sGeoThread = CreateThreadPatiently(GeoMain, NULL, 64 * 1024, priority - 1, core, false);
    sGeoCore = sGeoThread ? core : -1;
    if (!sGeoThread) {
        NitroPort_Gx3dStopThread();
        NitroPort_Log("[perf] geometry on the game's thread (no core %d)", core);
        LogThreadTrouble("geometry", 64 * 1024, priority - 1, core);
        return;
    }
    NitroPort_Log("[perf] geometry on core %d", core);
}

static void StartGeometry(s32 priority, bool new3ds)
{
    static const u32 limits[] = { 80, 60, 40, 30 };
    char choice[16] = "";
    FILE *f = fopen(GEOMETRY_PATH, "r");
    size_t i;

    if (f != NULL) {
        if (fgets(choice, sizeof(choice), f) == NULL) {
            choice[0] = 0;
        }
        fclose(f);
    }
    if (strncmp(choice, "off", 3) == 0) {
        NitroPort_Log("[perf] geometry on the game's thread (" GEOMETRY_PATH ")");
        return;
    }
    if (new3ds && strncmp(choice, "core 1", 6) != 0) {
        StartGeometryOn(priority, 2);
        if (sGeoThread) {
            return;
        }
    }
    /* Core 1: the program's share of it first (engine B's drawer goes there
     * with it, StartDrawers). */
    for (i = 0; i < sizeof(limits) / sizeof(limits[0]); i++) {
        if (R_SUCCEEDED(APT_SetAppCpuTimeLimit(limits[i]))) {
            sGeoCpuLimit = limits[i];
            break;
        }
    }
    if (sGeoCpuLimit == 0) {
        NitroPort_Log("[perf] geometry on the game's thread (no share of core 1)");
        return;
    }
    GeometryOps();
    sGeoThread = threadCreate(GeoMain, NULL, 64 * 1024, priority - 1, 1, false);
    if (!sGeoThread) {
        NitroPort_Gx3dStopThread();
        NitroPort_Log("[perf] geometry on the game's thread (no thread on core 1)");
        LogThreadTrouble("geometry", 64 * 1024, priority - 1, 1);
        return;
    }
    sGeoCore = 1;
    NitroPort_Log("[perf] geometry on core 1 (%lu%% of it)", (unsigned long)sGeoCpuLimit);
}

/* ------------------------------------------------------- New 3DS speed-up */
/* 804 MHz and the L2 cache (otherwise 268 MHz, as an Old 3DS). libctru's
 * osSetSpeedupEnable does it through the ptm:sysm service, and quietly
 * nothing if the program can't use that service. The core speed check
 * (log 4d7b483a) timed jobs at about the speed of 268 MHz, so it's done
 * here again with each step's result kept for the log. libctru still does
 * it again when the program comes back from the HOME menu. */
static Result sSpeedupService = -1, sSpeedupSet = -1;

static void EnableSpeedup(void)
{
    osSetSpeedupEnable(true);
    sSpeedupService = ptmSysmInit();
    if (R_SUCCEEDED(sSpeedupService)) {
        sSpeedupSet = PTMSYSM_ConfigureNew3DSCPU(3);
        ptmSysmExit();
    }
}

/* Opened by the HOME Menu version (the forwarder, forwarder/main.c, which
 * passes "--home-menu=<its title ID>"): that title's ID, else 0
 * (NoteForwarder). */
#define FORWARDED_ARG "--home-menu="
static u64 sForwarder;
/* (and, when it made its own title Luma3DS's homebrew title to open the
 * game in its place, so the HOME Menu shows its icon: the homebrew title to
 * put back, which the forwarder's next start then runs as itself) */
#define HB_TITLE_ARG "--hb-title="
static u64 sHbTitleRestored;   /* (NoteForwarder: logged later) */

static void LogSpeedup(bool new3ds)
{
    if (sForwarder != 0) {
        NitroPort_Log("[platinum] opened by the HOME Menu version (%016llX), %s", (unsigned long long)sForwarder,
                      sHbTitleRestored ? "in its own title" : "in the homebrew title");
        if (sHbTitleRestored) {
            NitroPort_Log("[platinum] the homebrew title %016llX put back for next time",
                          (unsigned long long)sHbTitleRestored);
        }
    }
    /* (how much memory the system gave the program: the .cia on a New 3DS
     * should have the 124 MB mode, issue #188) */
    NitroPort_Log("[memory] the program's region %lu MB (%s), the program itself %lu KB; heap %lu KB, linear heap %lu KB",
                  (unsigned long)(osGetMemRegionSize(MEMREGION_APPLICATION) >> 20),
                  osGetMemRegionSize(MEMREGION_APPLICATION) >= (100u << 20) ? "the New 3DS's larger mode"
                                                                           : "the 64 MB mode",
                  (unsigned long)((osGetMemRegionUsed(MEMREGION_APPLICATION) - __ctru_heap_size - __ctru_linear_heap_size) >> 10),
                  (unsigned long)(__ctru_heap_size >> 10), (unsigned long)(__ctru_linear_heap_size >> 10));
    if (new3ds && osGetMemRegionSize(MEMREGION_APPLICATION) < (100u << 20)) {
        NitroPort_Log("[memory] a New 3DS in the 64 MB mode: from the HOME Menu, an old Luma3DS gives the .cia this "
                      "(issue #188: update Luma3DS); the Homebrew Launcher opened from the Rosalina menu does too");
    }
    if (!new3ds) {
        return;
    }
    if (R_FAILED(sSpeedupService)) {
        NitroPort_Log("[perf] New 3DS speed-up (804 MHz, L2 cache): OFF, the ptm:sysm service isn't available to the program (%08lx)",
                      (unsigned long)sSpeedupService);
    } else if (R_FAILED(sSpeedupSet)) {
        NitroPort_Log("[perf] New 3DS speed-up (804 MHz, L2 cache): OFF, ptm:sysm refused it (%08lx)",
                      (unsigned long)sSpeedupSet);
    } else {
        NitroPort_Log("[perf] New 3DS speed-up (804 MHz, L2 cache): asked for, and accepted");
    }
}

/* ------------------------------------------------------ core speed check */
/* The same small jobs timed on each core the program uses, once at start
 * (a [perf] line): plain integer work, 64-bit multiplies (the geometry's
 * fixed point) and double divisions (its screen positions). The geometry
 * thread's scenes took several times longer on the 3DS than its work
 * suggests; this says whether a core (core 1 is shared with the system)
 * or a kind of work is the slow one. */
typedef struct SpeedJob {
    int kind;        /* 0 integer, 1 64-bit multiply, 2 double divide */
    u64 ticks;
    volatile u32 sink;
    volatile double start;   /* 1.0 */
} SpeedJob;

static void SpeedJobMain(void *arg)
{
    SpeedJob *job = arg;
    u64 start = svcGetSystemTick();
    u32 i;

    if (job->kind == 0) {
        u32 x = 12345;

        for (i = 0; i < 4000000u; i++) {
            x = x * 1103515245u + 12345u;
            x ^= x >> 7;
        }
        job->sink = x;
    } else if (job->kind == 1) {
        s64 acc = 1;
        s32 a = 4096, b = -3000;

        for (i = 0; i < 2000000u; i++) {
            acc += (s64)a * b;
            a = (s32)(acc >> 12) | 1;
            b += 7;
        }
        job->sink = (u32)acc;
    } else {
        double d = job->start;   /* (read at run time: not worked out by the compiler) */

        for (i = 0; i < 300000u; i++) {
            d = (d + 1.5) / (d * 0.5 + 2.0);
        }
        job->sink = (u32)(d * 1000.0);
    }
    job->ticks = svcGetSystemTick() - start;
    threadExit(0);
}

/* The three jobs on one core, at the geometry thread's priority; the
 * milliseconds each took into ms[], or -1 if no thread could start. */
static void TimeCore(int core, s32 priority, double ms[3])
{
    int kind;

    for (kind = 0; kind < 3; kind++) {
        static SpeedJob job;
        Thread t;

        memset(&job, 0, sizeof(job));
        job.kind = kind;
        job.start = 1.0;
        t = threadCreate(SpeedJobMain, &job, 16 * 1024, priority, core, false);
        if (t == NULL) {
            ms[kind] = -1.0;
            if (core != 1 && kind == 0) {   /* (core 1: no share of it, as usual) */
                LogThreadTrouble("core speed check", 16 * 1024, priority, core);
            }
            continue;
        }
        threadJoin(t, UINT64_MAX);
        threadFree(t);
        ms[kind] = (double)job.ticks * 1000.0 / SYSCLOCK_ARM11;
    }
}

static void CheckCoreSpeed(s32 priority, bool new3ds)
{
    double ms[3][3];
    int core, cores = new3ds ? 3 : 2;
    char line[256];
    int used = 0;

    for (core = 0; core < cores; core++) {
        TimeCore(core, priority - 1, ms[core]);
        used += snprintf(line + used, sizeof(line) - (size_t)used, "%score %d: %.1f / %.1f / %.1f",
                         core ? "; " : "", core, ms[core][0], ms[core][1], ms[core][2]);
        if (used >= (int)sizeof(line)) {
            break;
        }
    }
    LogSpeedup(new3ds);
    /* The integer job is 4M rounds of about 7 cycles: ~35 ms at 804 MHz,
     * ~105 ms at 268 MHz (core 1 a quarter more: its share is 80%). */
    NitroPort_Log("[perf] core speed, ms for the same jobs (integer / 64-bit multiply / double divide; integer ~35 ms at 804 MHz, ~105 at 268): %s", line);
}

static void StopGeometry(void)
{
    if (!sGeoThread) {
        return;
    }
    sGeoRunning = 0;
    LightEvent_Signal(&sGeoWorkerEvent);
    /* The game's thread may still be sending it work: don't wait long. */
    if (R_SUCCEEDED(threadJoin(sGeoThread, 200000000ULL))) {
        threadFree(sGeoThread);
    } else {
        sStopFailed = true;
        NitroPort_Log("[quit] the geometry thread didn't stop");
    }
    sGeoThread = NULL;
}

/* The game's main thread: the DS gave it 16 KB; GCC's code and the port's
 * own want more. */
#define GAME_STACK_SIZE (1024 * 1024)

static PrintConsole sTop;
static PrintConsole sBottom;
static FILE *sLog;
static volatile unsigned long sFrame;
static LightEvent sQuit;
static PlatinumSettings sSettings;
static volatile bool sWatchdogHasHome;   /* the main thread handles HOME */
/* (declared above) sShowLog: the log instead of the game; sScreensDirty:
 * redraw the borders / consoles. */

/* ---------------------------------------------------------------- logging */

/* The last lines, to show again when switching to the log. */
#define KEEP_LINES 24
static char sLines[KEEP_LINES][128];
static int sLineCount;
static char sStatus[64] = "Starting";
/* Lines come from several threads (the game's, the geometry thread's). */
static LightLock sLogLock;

/* The log file is written by a thread of its own, from lines kept in
 * memory: written and flushed on the thread that logged, a line cost the
 * SD card's time (~10 ms), and the [perf] lines every two seconds held the
 * game up 35 ms each time (log of 2026-10-15: a 50-59 ms frame at each, a
 * stutter every two seconds). A crash, a stop and closing write what's
 * waiting at once (sLogDirect). */
#define LOG_BUF_BYTES (64 * 1024)
static char sLogBuf[LOG_BUF_BYTES];
static size_t sLogEnd, sLogUsed;        /* the ring: written up to sLogEnd, sLogUsed bytes waiting */
static unsigned sLogDropped;            /* lines left out (the ring full) */
static LightLock sLogFileLock;
static LightEvent sLogWake;
static Thread sLogThread;
static volatile bool sLogThreadRunning;
static volatile bool sLogDirect = true; /* (until the thread runs) */
/* The time spent writing the log to the card (NoteGameStall: a stall with
 * the game's reads of the card waiting on it). */
static volatile u64 sLogWriteTicks;

/* What's waiting, into the file. */
static void LogWritePending(void)
{
    static char chunk[4096];
    unsigned dropped;

    if (sLog == NULL) {
        return;
    }
    u64 writeStart = svcGetSystemTick();
    LightLock_Lock(&sLogFileLock);
    for (;;) {
        size_t n, start, first;

        LightLock_Lock(&sLogLock);
        n = sLogUsed < sizeof(chunk) ? sLogUsed : sizeof(chunk);
        start = (sLogEnd + LOG_BUF_BYTES - sLogUsed) % LOG_BUF_BYTES;
        first = n < LOG_BUF_BYTES - start ? n : LOG_BUF_BYTES - start;
        memcpy(chunk, sLogBuf + start, first);
        memcpy(chunk + first, sLogBuf, n - first);
        sLogUsed -= n;
        dropped = sLogDropped;
        sLogDropped = 0;
        LightLock_Unlock(&sLogLock);
        if (n == 0) {
            break;
        }
        fwrite(chunk, 1, n, sLog);
    }
    if (dropped) {
        fprintf(sLog, "[log] %u lines left out (too many at once)\n", dropped);
    }
    fflush(sLog);
    /* On the card now, not when the file is closed: the program may not
     * get that far (a crash, closed from the HOME Menu, the power off). */
    fsync(fileno(sLog));
    LightLock_Unlock(&sLogFileLock);
    __atomic_fetch_add(&sLogWriteTicks, svcGetSystemTick() - writeStart, __ATOMIC_RELAXED);
}

/* Whether the game read files lately: the log isn't written then (below). */
static bool LogGameReading(void)
{
    static uint32_t lastReads, lastDiskReads;
    uint32_t reads, diskReads;
    uint64_t bytes, micros;
    bool reading;

    NitroPort_FsReadStats(&reads, &bytes, &micros);
    NitroPort_PakDiskStats(&diskReads, &bytes);
    reading = reads != lastReads || diskReads != lastDiskReads;
    lastReads = reads;
    lastDiskReads = diskReads;
    return reading;
}

static void LogMain(void *unused)
{
    (void)unused;
    while (__atomic_load_n(&sLogThreadRunning, __ATOMIC_ACQUIRE)) {
        LightEvent_Wait(&sLogWake);
        /* (lines come in bunches: written together) */
        svcSleepThread(50000000LL);
        /* Not while the game reads files: the card does one thing at a
         * time, and its reads waited on the log's writing (going into
         * Oreburgh City, 2026-11-09: 377 small reads, 1 of them from the
         * card, took 1.2 s). Written once it's been quiet for 0.3 s; at
         * the latest after 10 s, or with the ring half full. */
        LogGameReading();
        for (int waited = 0, quiet = 0; waited < 100 && quiet < 3; waited++) {
            size_t used;

            svcSleepThread(100000000LL);
            LightLock_Lock(&sLogLock);
            used = sLogUsed;
            LightLock_Unlock(&sLogLock);
            if (used > LOG_BUF_BYTES / 2 || !__atomic_load_n(&sLogThreadRunning, __ATOMIC_ACQUIRE) || sLogDirect) {
                break;
            }
            quiet = LogGameReading() ? 0 : quiet + 1;
        }
        LogWritePending();
    }
    threadExit(0);
}

/* Lowest priority: on core 1 if the program has a share of it, else on
 * the game's core, where it runs while the game waits for its V-blank. (A
 * thread on core 1 without a share of it may never run: whether the
 * program has one depends on how it was started, the .3dsx or the HOME
 * Menu version.) */
static void StartLogThread(void)
{
    u32 core1 = 0;

    LightLock_Init(&sLogFileLock);
    LightEvent_Init(&sLogWake, RESET_ONESHOT);
    __atomic_store_n(&sLogThreadRunning, true, __ATOMIC_RELEASE);
    if (R_SUCCEEDED(APT_GetAppCpuTimeLimit(&core1)) && core1 > 0) {
        sLogThread = threadCreate(LogMain, NULL, 16 * 1024, 0x3F, 1, false);
    }
    if (sLogThread == NULL) {
        sLogThread = threadCreate(LogMain, NULL, 16 * 1024, 0x3F, 0, false);
    }
    if (sLogThread == NULL) {
        __atomic_store_n(&sLogThreadRunning, false, __ATOMIC_RELEASE);
        return;
    }
    sLogDirect = false;
}

static void StopLogThread(void)
{
    sLogDirect = true;
    if (sLogThread != NULL) {
        __atomic_store_n(&sLogThreadRunning, false, __ATOMIC_RELEASE);
        LightEvent_Signal(&sLogWake);
        if (R_SUCCEEDED(threadJoin(sLogThread, 1000000000ULL))) {
            threadFree(sLogThread);
        }
        sLogThread = NULL;
    }
    LogWritePending();
}

void NitroPort_Log(const char *fmt, ...)
{
    char line[640], entry[660];
    va_list args;
    int len;

    va_start(args, fmt);
    vsnprintf(line, sizeof(line), fmt, args);
    va_end(args);

    LightLock_Lock(&sLogLock);
    snprintf(sLines[sLineCount % KEEP_LINES], sizeof(sLines[0]), "%s", line);
    sLineCount++;
    if (sShowLog && !sScreensDirty) {
        consoleSelect(&sBottom);
        printf("%s\n", line);
    }
    len = snprintf(entry, sizeof(entry), "[%6lu] %s\n", sFrame, line);
    if (len > (int)sizeof(entry) - 1) {
        len = (int)sizeof(entry) - 1;
    }
    if (sLog != NULL && len > 0) {
        if (sLogUsed + (size_t)len > LOG_BUF_BYTES) {
            sLogDropped++;
        } else {
            size_t first = (size_t)len < LOG_BUF_BYTES - sLogEnd ? (size_t)len : LOG_BUF_BYTES - sLogEnd;

            memcpy(sLogBuf + sLogEnd, entry, first);
            memcpy(sLogBuf, entry + first, (size_t)len - first);
            sLogEnd = (sLogEnd + (size_t)len) % LOG_BUF_BYTES;
            sLogUsed += (size_t)len;
        }
    }
    LightLock_Unlock(&sLogLock);
    if (sLog != NULL) {
        if (sLogDirect) {
            LogWritePending();
        } else {
            LightEvent_Signal(&sLogWake);
        }
    }
}

static void DrawStatus(void)
{
    consoleSelect(&sTop);
    printf("\x1b[8;0H\x1b[2K%s", sStatus);
}

/* Put the consoles back on both screens: the title and status above, the
 * kept log lines below. */
static void DrawLogScreens(void)
{
    int i, first = sLineCount > KEEP_LINES ? sLineCount - KEEP_LINES : 0;

    consoleInit(GFX_TOP, &sTop);
    consoleInit(GFX_BOTTOM, &sBottom);
    consoleSelect(&sTop);
    printf("\n  Pokemon Platinum - 3DS port\n");
    printf("  The game's own code, running natively.\n\n");
    printf("  Log: " LOG_PATH " (the one before: log_prev.txt)\n");
    DrawStatus();
    consoleSelect(&sBottom);
    for (i = first; i < sLineCount; i++) {
        printf("%s\n", sLines[i % KEEP_LINES]);
    }
}

static void ShowLog(bool on)
{
    if (sShowLog != on) {
        sShowLog = on;
        sScreensDirty = true;
    }
}

/* The log on the screens now (no drawing going on: before the game's
 * first frame). */
static void ShowLogNow(void)
{
    ShowLog(true);
    if (sScreensDirty) {
        sScreensDirty = false;
        DrawLogScreens();
    }
}

/* (before the game's first frame: the log on the screens) until the player
 * presses START, or closes the program from the HOME menu. */
static void WaitForStart(void)
{
    NitroPort_Log("Press START to quit.");
    while (aptMainLoop()) {
        hidScanInput();
        if (hidKeysDown() & KEY_START) {
            break;
        }
        gspWaitForVBlank();
    }
}

static void Status(const char *fmt, ...)
{
    va_list args;

    va_start(args, fmt);
    vsnprintf(sStatus, sizeof(sStatus), fmt, args);
    va_end(args);
    if (sShowLog && !sScreensDirty) {
        DrawStatus();
    }
}

/* ------------------------------------------------------------- quitting */

/* Ask the main thread to shut down, and stop this thread for good. */
static void Quit(void) __attribute__((noreturn));

static void Quit(void)
{
    __atomic_store_n(&sQuitting, true, __ATOMIC_SEQ_CST);
    __atomic_store_n(&sSuspended, true, __ATOMIC_SEQ_CST);   /* (no more frames handed out) */
    LightEvent_Signal(&sQuit);
    for (;;) {
        svcSleepThread(1000000000LL);
    }
}

static void WaitForDrawing(void);

/* Leave a message on screen until the player presses START, then quit. */
static void StopWithMessage(void) __attribute__((noreturn));

static void StopWithMessage(void)
{
    sLogDirect = true;
    LogWritePending();
    WaitForDrawing();
    ShowLog(true);
    if (sScreensDirty) {
        sScreensDirty = false;
        DrawLogScreens();
    }
    NitroPort_Log("Press START to quit.");
    while (aptMainLoop()) {
        hidScanInput();
        if (hidKeysDown() & KEY_START) {
            break;
        }
        gfxFlushBuffers();
        gfxSwapBuffers();
        gspWaitForVBlank();
    }
    Quit();
}

void NitroPort_Terminate(void)
{
    NitroPort_Log("The game stopped itself (OS_Terminate).");
    StopWithMessage();
}

static volatile bool sRestarting;   /* (NitroPort_ResetSystem: started again as the program closes) */
static void NoteForwarder(int argc, char **argv)
{
    int i;

    for (i = 1; i < argc; i++) {
        if (argv[i] != NULL && strncmp(argv[i], FORWARDED_ARG, strlen(FORWARDED_ARG)) == 0) {
            sForwarder = strtoull(argv[i] + strlen(FORWARDED_ARG), NULL, 16);
        }
    }
    for (i = 1; i < argc; i++) {
        if (argv[i] != NULL && strncmp(argv[i], HB_TITLE_ARG, strlen(HB_TITLE_ARG)) == 0) {
            /* Luma3DS's shared page (forwarder/main.c): the title selected
             * becomes the homebrew title as this program closes. Only with
             * this title the homebrew title now (the page as known). */
            volatile u64 *hbldr = (volatile u64 *)(OS_SHAREDCFG_VADDR + 0x800);
            u64 restore = strtoull(argv[i] + strlen(HB_TITLE_ARG), NULL, 16), self = 0;
            s64 luma = 0;

            if (restore != 0 && R_SUCCEEDED(svcGetSystemInfo(&luma, 0x10000, 0)) &&
                R_SUCCEEDED(APT_GetProgramID(&self)) && hbldr[0] == self) {
                hbldr[1] = restore;
                sHbTitleRestored = restore;
            }
        }
    }
}

/* The game's soft reset (L + R + START + SELECT, or after a link error):
 * the program closes as from the HOME menu (the save's file written) and
 * the system starts it again (libctru's chainload to itself: the HOME
 * menu jumps back to this title). Opened by the HOME Menu version's
 * forwarder: a jump back to that, which opens the game again. Started from
 * the Homebrew Launcher (a .3dsx) there's no jumping back: it closes to the
 * launcher. */
void NitroPort_ResetSystem(uint32_t parameter)
{
    NitroPort_Log("The game asked to restart (OS_ResetSystem %lu): restarting", (unsigned long)parameter);
    if (envIsHomebrew() && sForwarder != 0) {
        aptSetChainloader(sForwarder, MEDIATYPE_SD);
        sRestarting = true;
    } else if (envIsHomebrew()) {
        NitroPort_Log("(started from the Homebrew Launcher: it closes to the launcher instead)");
    } else {
        aptSetChainloaderToSelf();
        sRestarting = true;
    }
    Quit();
}

/* ------------------------------------------------------------- crashes */

static void OnException(ERRF_ExceptionInfo *info, CpuRegisters *regs)
{
    static const char *const kinds[] = {
        "prefetch abort", "data abort", "undefined instruction", "VFP exception"
    };
    const char *kind = (unsigned)info->type < 4 ? kinds[info->type] : "exception";

    sLogDirect = true;   /* (what's waiting, and these, into the file now) */
    NitroPort_Log("CRASH: %s at pc=%08lx (address %08lx)", kind,
                  (unsigned long)regs->pc, (unsigned long)info->far);
    NitroPort_Log("lr=%08lx sp=%08lx cpsr=%08lx", (unsigned long)regs->lr,
                  (unsigned long)regs->sp, (unsigned long)regs->cpsr);
    NitroPort_Log("r0=%08lx r1=%08lx r2=%08lx r3=%08lx", (unsigned long)regs->r[0],
                  (unsigned long)regs->r[1], (unsigned long)regs->r[2],
                  (unsigned long)regs->r[3]);
    NitroPort_Log("Look up pc and lr in pokeplatinum.elf (arm-none-eabi-addr2line).");
    if (__atomic_load_n(&sQuitting, __ATOMIC_SEQ_CST)) {
        /* Closing anyway: no message to wait on (nobody sees it, and the
         * program would never close). */
        NitroPort_Log("(while closing: the program ends now)");
        LogWritePending();
        svcExitProcess();
    }
    StopWithMessage();
}

static void CatchCrashes(void)
{
    threadOnException(OnException, RUN_HANDLER_ON_FAULTING_STACK, WRITE_DATA_TO_FAULTING_STACK);
}

/* Every thread the port starts for the game catches its crashes too. */
void NitroPort_PlatformThreadStarted(void)
{
    CatchCrashes();
}

/* -------------------------------------------------------------- a frame */

static uint16_t DsButtons(u32 held)
{
    uint16_t ds = 0;

    if (held & KEY_A)      ds |= PLATINUM_BUTTON_A;
    if (held & KEY_B)      ds |= PLATINUM_BUTTON_B;
    if (held & KEY_X)      ds |= PLATINUM_BUTTON_X;
    if (held & KEY_Y)      ds |= PLATINUM_BUTTON_Y;
    if (held & KEY_L)      ds |= PLATINUM_BUTTON_L;
    if (held & KEY_R)      ds |= PLATINUM_BUTTON_R;
    if (held & KEY_START)  ds |= PLATINUM_BUTTON_START;
    if (held & KEY_SELECT) ds |= PLATINUM_BUTTON_SELECT;
    /* The D-pad or the Circle Pad. */
    if (held & KEY_UP)     ds |= PLATINUM_KEY_UP;
    if (held & KEY_DOWN)   ds |= PLATINUM_KEY_DOWN;
    if (held & KEY_LEFT)   ds |= PLATINUM_KEY_LEFT;
    if (held & KEY_RIGHT)  ds |= PLATINUM_KEY_RIGHT;
    return ds;
}

/* ------------------------------------------------------------- the screens */

/* DS colour (bits 0-4 red, 5-9 green, 10-14 blue) to the 3DS's RGB565. */
static u16 sToRgb565[32768];

static void MakeColorTable(void)
{
    int c;

    for (c = 0; c < 32768; c++) {
        int r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31;

        sToRgb565[c] = (u16)((r << 11) | (g << 6) | (g >> 4) | b);
    }
}

/* The 3DS's framebuffers are stored rotated: each column of the screen,
 * bottom to top, is a run of 240 pixels. */
static void Blit(gfxScreen_t screen, const u16 *ds, int left)
{
    u16 width, height;
    u16 *fb = (u16 *)gfxGetFramebuffer(screen, GFX_LEFT, &width, &height);
    int x, y, y0;

    /* The framebuffer is in columns. Eight lines at a time: the eight
     * source lines stay in the cache while their columns are written. */
    for (y0 = 0; y0 < 192; y0 += 8) {
        for (x = 0; x < 256; x++) {
            u16 *column = fb + (size_t)(left + x) * 240 + (239 - 24) - y0;
            const u16 *src = ds + y0 * 256 + x;

            for (y = 0; y < 8; y++) {
                column[-y] = sToRgb565[src[y * 256] & 0x7FFF];
            }
        }
    }
}

static void ClearScreens(void)
{
    int i;

    for (i = 0; i < 2; i++) {
        u16 width, height;
        u8 *top = gfxGetFramebuffer(GFX_TOP, GFX_LEFT, &width, &height);

        memset(top, 0, (size_t)width * height * 2);
        u8 *bottom = gfxGetFramebuffer(GFX_BOTTOM, GFX_LEFT, &width, &height);

        memset(bottom, 0, (size_t)width * height * 2);
        gfxFlushBuffers();
        gfxSwapBuffers();
    }
}

/* -------------------------------------------------------- drawing threads */

/*
 * Each drawing thread draws one or both screens when the game hands it a
 * frame, then shows them (each screen is double buffered: the one drawn is
 * shown from the next V-blank). It reads the game's display state (the
 * registers, palettes, OAM and VRAM) as it is, as the DS's display does.
 *
 * Right after V-blank the game changes that state for its next picture
 * (screen fades, OAM, palettes, VRAM transfers). On the DS that happens
 * before the screen starts drawing. Here a screen must not be drawn in the
 * middle of it: at the start of each move a battle puts a copy of the
 * Pokemon on screen as a sprite, and gives it the Pokemon's colours in the
 * same V-blank; drawn in between, the Pokemon showed up grey for a frame.
 * So the game hands the drawers a frame once that work is done
 * (NitroPort_VBlankWorkDone), and before the next V-blank's work it waits
 * for a drawer on another core that's still reading (NitroPort_OnFrame).
 */
typedef struct Drawer {
    Thread thread;
    LightEvent go;
    int screens;             /* bit 0: engine A's screen (3D), bit 1: engine B's */
    int core;
    s32 priority;            /* while it shows what it drew */
    s32 readPriority;        /* while it reads the game's display state */
    volatile bool busy;      /* drawing a frame */
    volatile bool reading;   /* reading the game's display state for it */
    volatile bool aOnTop;    /* engine A on the upper screen, for this frame */
    volatile u32 stamp;      /* the V-blank count when it was handed this frame */
    volatile bool quit;
    u32 images;              /* 3D images out when it was handed its last frame */
    volatile u64 ticks;      /* time spent drawing, for [perf] */
    volatile u64 showTicks;  /* of it, handing pictures over (the remaster: upscaled, ShowScreen) */
    volatile unsigned count; /* frames handled */
    volatile unsigned drawn; /* screens drawn (not unchanged) */
    volatile u64 convertTicks;   /* converting 3D images between frames */
    volatile unsigned converted; /* 3D images converted between frames */
} Drawer;

/* Drawers go by engine, not by screen: engine A (with the 3D, the costly
 * one) gets the New 3DS's second core whichever screen it's on. */
#define ENGINE_A 1
#define ENGINE_B 2

static Drawer sDrawers[2];
static int sDrawerCount;
static volatile bool sDrawersStarted;   /* (for the GPU thread) */
/* The screens were cleared (back from the log): draw them even if the
 * game's picture didn't change. 0: upper, 1: lower. */
static volatile bool sMustDraw[2];

/* Each screen's picture, in the DS's colours. */
static u16 sPixels[2][256 * 192];   /* 0: upper, 1: lower */
/* (the remaster) The lower screen not drawn: the menu's panel shows the map
 * over it (its drawer's). */
static bool sLowerHidden;

/* Engine A shows on the upper screen when POWCNT1 says so. */
static bool OnTop(int engine, bool aOnTop)
{
    return (engine == 0) == aOnTop;
}

/* (the remaster) The upper screen's last picture of engine A a battle's
 * start stretched over it (NitroRender2DSplit.stretch): its lines noted
 * each frame then (DrawFrame), for the compositor's slices. */
static volatile bool sStretchShown;

/* What an engine shows, from the game's display state, into its screen's
 * picture. False if it didn't change: that screen keeps showing what it
 * does (not drawn, not swapped). */
/* (RenderScreen) Whether an engine's picture just drawn was its sprites
 * made again and nothing else (NitroPort_Render2DLastSpritesOnly): quick
 * to hand over, its layers as they were. */
static bool sSpritesOnlyDrawn[2];
/* (RenderScreen) Whether engine A's picture just drawn has a BG's band the
 * compositor draws (gpuCircleOn 3: an HM's cut-in). */
static bool sBandDrawn;

static bool RenderScreen(int engine, bool aOnTop, u32 stamp)
{
    bool top = OnTop(engine, aOnTop);
    u16 *ds = sPixels[top ? 0 : 1];

    if (sRemaster) {
        /* The remaster: the picture in two layers, into the compositor's
         * buffers for the engine; published (upscaled) by ShowScreen. */
        ComposeLayers *layers = NitroPort_ComposeLayersOf(engine);
        NitroRender2DSplit split;
        int drawn;

        memset(&split, 0, sizeof(split));
        split.over = layers->over;
        split.overAlpha = layers->overAlpha;
        split.snapshot = 1;   /* (the state taken when the frame was handed over: DrawFrame) */
        split.windowsToEdge = 1;
        /* The upper screen: the wider canvas (port_wide.c's layout). */
        if (top) {
            /* (the menu's panel showing it: at the DS's width; that
             * changing, drawn again) */
            static int shownInPanel;
            int inPanel = NitroPort_LowerMenuPanelShowsUpper();

            if (sCompose.wide && !inPanel) {
                NitroPort_WideLayout(engine, &split);
            }
            /* (the field's weather: its BG drawn by the compositor itself,
             * scrolled on the GPU, the picture not drawn again as it
             * scrolls; not in the menu's panel) */
            if (engine == 0 && !inPanel && NitroPort_ComposeDrawsBgs()) {
                split.gpuBgs = NitroPort_RepeatingBgs();
            }
            /* (the place name sign: its band drawn by the compositor, where
             * the BG's scroll has it in the frame shown, halfway in the
             * in-between frames, the picture not drawn again as it slides;
             * on the field at the DS's pixel size, a pixel a pixel) */
            if (engine == 0 && !inPanel && NitroPort_ComposeDrawsSigns() && split.top > 0 && split.height > 192) {
                split.gpuSigns = 1 << 3;
            }
            /* (the HM cut-in: its sprites drawn by the compositor, each
             * where it is in the frame shown, halfway in the in-between
             * frames, the picture not drawn again as they move) */
            /* (a circle fade: drawn by the compositor, its radius halfway in
             * the in-between frames, the picture not drawn again as it
             * closes or opens) */
            /* (and one BG in a band of lines: the HM cut-in's band, opening
             * and closing at 60 frames a second, drawn by the compositor
             * from the BG's picture) */
            if (engine == 0 && !inPanel) {
                split.gpuCircle = NitroPort_ComposeDrawsBgs() ? 3 : 1;
            }
            /* (a battle's start: its windows' black edges drawn by the
             * compositor with the 3D's slices, both halfway in the
             * in-between frames) */
            if (engine == 0 && !inPanel) {
                split.gpuSpans = 1;
            }
            if (engine == 0 && !inPanel && NitroPort_ComposeDrawsObjs() && NitroPort_GpuSprites()) {
                static NitroGpuObj objs[NITRO_GPU_OBJ_MAX];
                static uint16_t atlas[NITRO_GPU_OBJ_ATLAS_W * NITRO_GPU_OBJ_ATLAS_H];

                /* (and a weather's drops: 2, behind the place name sign) */
                split.gpuObjs = NitroPort_GpuSprites();
                split.gpuObj = objs;
                split.gpuObjAtlas = atlas;
            }
            if (__atomic_exchange_n(&shownInPanel, inPanel, __ATOMIC_ACQ_REL) != inPanel) {
                sMustDraw[0] = true;
            }
        }
        /* (the field on the lower screen, the Underground, at the DS's
         * pixel size: its 320 x 240, the DS's picture in the middle) */
        if (!top && sCompose.wide) {
            NitroPort_WideLayoutLower(engine, &split);
        }
        /* The lower screen as the menu's tall panel: drawn on below the
         * DS's 192 rows (nitro_port_lowermenu.h). */
        if (!top && NitroPort_LowerMenuOn() && NitroPort_LowerMenuTall()) {
            split.height = NITRO_LOWERMENU_TALL_LINES;
        }
        /* The menu's panel showing the map: the DS's lower screen (the
         * Pokétch underneath) isn't shown, so not drawn; drawn whole again
         * once it's shown. Its master brightness still counts (the whole
         * menu fades with it, as with the field's fades): drawn when that
         * changes. */
        if (!top && NitroPort_LowerMenuOn() && !NitroPort_LowerMenuKeptShown() &&
            NitroPort_LowerMenuPanel() == NITRO_LOWERMENU_PANEL_MAP && !layers->displayOff && !sMustDraw[1] &&
            (int)NitroPort_Render2DMasterBright(engine, 1) == layers->masterBright) {
            sLowerHidden = true;
            return false;
        }
        if (!top && sLowerHidden) {
            sLowerHidden = false;
            sMustDraw[1] = true;
        }
        if (sMustDraw[top ? 0 : 1]) {
            sMustDraw[top ? 0 : 1] = false;
            NitroPort_Render2DSplit(engine, layers->under, &split);
            drawn = 1;
            sSpritesOnlyDrawn[engine ? 1 : 0] = false;
        } else {
            drawn = NitroPort_Render2DSplitIfChanged(engine, layers->under, &split);
            sSpritesOnlyDrawn[engine ? 1 : 0] = drawn && NitroPort_Render2DLastSpritesOnly(engine);
        }
        if (!drawn) {
            return false;
        }
        /* A picture drawn as the screen is blanked: the registers are the
         * frame's, taken as it was handed over, but the VRAM is read as it
         * is now, and the game may have moved on. A battle's start (the
         * Galactic boss's) ends with the master brightness to black and
         * its BG cleared in the same frame: drawn a frame later, the BG
         * cleared and the brightness not yet, the field showed whole for a
         * frame, 2026-11-01. With the master brightness at full black or
         * white now but not in the frame taken, the picture isn't
         * published: the one before stays, and the next frame's has the
         * brightness. */
        if (top && engine == 0) {
            unsigned now = NitroPort_Render2DMasterBright(engine, 0), taken = (unsigned)split.masterBright;
            bool blankNow = ((now >> 14) & 3) != 0 && (now & 0x1F) >= 16;
            bool blankTaken = ((taken >> 14) & 3) != 0 && (taken & 0x1F) >= 16;

            if (blankNow && !blankTaken) {
                sMustDraw[0] = true;
                return false;
            }
        }
        layers->has3d = split.has3d && layers->over != NULL;
        layers->scroll3d = split.scroll3d;
        layers->scroll3dLines = split.scroll3dLines;
        if (split.scroll3dLines) {
            memcpy(layers->scroll3dLine, split.scroll3dLine, sizeof(layers->scroll3dLine));
        }
        layers->gpuSpansOn = split.gpuSpansOn;
        if (split.gpuSpansOn) {
            memcpy(layers->spanLo, split.spanLo, sizeof(layers->spanLo));
            memcpy(layers->spanHi, split.spanHi, sizeof(layers->spanHi));
        }
        layers->tint3d = split.tint3d;
        layers->eva = split.eva;
        layers->evb = split.evb;
        layers->gpuBg = split.gpuBgLeftOut ? __builtin_ctz((unsigned)split.gpuBgLeftOut) : -1;
        layers->gpuBgEva = split.gpuBgEva;
        layers->gpuBgEvb = split.gpuBgEvb;
        layers->gpuBgHofs = split.gpuBgHofs;
        layers->gpuBgVofs = split.gpuBgVofs;
        layers->gpuBgKey = split.gpuBgKey;
        if (layers->gpuBg >= 0) {
            /* (its picture, made again only when it changed: read now,
             * from the state taken, as the rest was) */
            static uint16_t picture[256 * 256];
            static uint64_t pictureKey;
            static int pictureValid;

            if (!pictureValid || pictureKey != split.gpuBgKey) {
                pictureValid = NitroPort_Render2DBgPicture(layers->gpuBg, 1, picture);
                pictureKey = split.gpuBgKey;
            }
            layers->gpuBgPicture = pictureValid ? picture : NULL;
        }
        layers->gpuSign = split.gpuSignLeftOut ? __builtin_ctz((unsigned)split.gpuSignLeftOut) : -1;
        layers->gpuSignY = split.gpuSignY;
        layers->gpuSignRows = split.gpuSignRows;
        layers->gpuSignVofs = split.gpuSignVofs;
        layers->gpuSignKey = split.gpuSignKey;
        layers->gpuSignContent = split.gpuSignContent;
        layers->gpuSignPicture = NULL;
        if (layers->gpuSign > 0) {
            /* (its band's picture, made again only when it changed: from the
             * state taken, as the rest was) */
            static uint16_t signPicture[400 * NITRO_SIGN_MAX_ROWS];
            static uint64_t signKey;
            static int signValid;

            if (!signValid || signKey != split.gpuSignKey) {
                signValid = split.width <= 400 && NitroPort_Render2DSignPicture(&split, layers->gpuSign, signPicture);
                signKey = split.gpuSignKey;
            }
            layers->gpuSignPicture = signValid ? signPicture : NULL;
        }
        layers->gpuObjCount = split.gpuObjsLeftOut ? split.gpuObjCount : -1;
        layers->gpuObjsUnderSign = split.gpuObjsLeftOut && split.gpuSignLeftOut && split.gpuObjs == 2;
        layers->gpuObjsUnder = split.gpuObjsLeftOut ? split.gpuObjsUnder : 0;
        layers->gpuObjsBehind3d = split.gpuObjsLeftOut ? split.gpuObjsBehind3d : 0;
        layers->gpuCircle = split.gpuCircleOn;
        if (engine == 0) {
            sBandDrawn = split.gpuCircleOn == 3;
        }
        layers->gpuCircleX = split.gpuCircleX;
        layers->gpuCircleRight = split.gpuCircleRight;
        layers->gpuCircleY = split.gpuCircleY;
        layers->gpuCircleR = split.gpuCircleR;
        layers->gpuCircleColor = split.gpuCircleColor;
        layers->gpuObj = split.gpuObj;
        layers->gpuObjAtlas = split.gpuObjAtlas;
        layers->evy = split.evy;
        layers->masterBright = split.masterBright;
        layers->backdrop = split.backdrop;
        layers->width = split.width > 256 ? split.width : 256;
        /* (a tall picture: with the 3D too, on its first 192 lines) */
        layers->height = split.height > 192 ? split.height : 192;
        layers->top = split.top;
        layers->stretch = split.stretch;
        if (top && engine == 0) {
            __atomic_store_n(&sStretchShown, split.stretch != 0, __ATOMIC_RELEASE);
        }
        layers->stamp = stamp;
        layers->displayOff = 0;
        return true;
    }
    if (sMustDraw[top ? 0 : 1]) {
        sMustDraw[top ? 0 : 1] = false;
        NitroPort_Render2D(engine, ds);
        return true;
    }
    return NitroPort_Render2DIfChanged(engine, ds) != 0;
}

/* The picture onto its screen, shown from the next V-blank (false: the
 * remaster's compositor had no set free; drawn whole the next time). */
static bool ShowScreen(int engine, bool aOnTop)
{
    bool top = OnTop(engine, aOnTop);
    gfxScreen_t screen = top ? GFX_TOP : GFX_BOTTOM;
    u16 width, height;
    u8 *fb;

    if (sRemaster) {
        /* The layers upscaled into a texture, for the display thread (if
         * no set was free: drawn whole and published the next time). */
        bool published = NitroPort_ComposePublish(engine, top ? 0 : 1) != 0;

        if (!published) {
            sMustDraw[top ? 0 : 1] = true;
        }
        if (__atomic_load_n(&sGpuWakeReady, __ATOMIC_ACQUIRE)) {
            LightEvent_Signal(&sGpuWake);
        }
        return published;
    }
    Blit(screen, sPixels[top ? 0 : 1], top ? (400 - 256) / 2 : (320 - 256) / 2);
    fb = gfxGetFramebuffer(screen, GFX_LEFT, &width, &height);
    GSPGPU_FlushDataCache(fb, (u32)width * height * 2);
    gfxScreenSwapBuffers(screen, false);
    return true;
}

static void DrawerMain(void *arg)
{
    Drawer *d = arg;

    CatchCrashes();
    for (;;) {
        u64 start, showStart;
        bool drawA = false, drawB = false, lowered;

        LightEvent_Wait(&d->go);
        if (d->quit) {
            break;
        }
        if (!__atomic_load_n(&d->busy, __ATOMIC_ACQUIRE)) {
            /* No frame: woken because a 3D image was handed over
             * (DrawersImageHandedOver). Converted now, it's ready when the
             * next frame comes, and the game doesn't wait for that. */
            u64 convertStart = svcGetSystemTick();

            if (!sRemaster && NitroPort_Gx3dConvertPending()) {
                d->convertTicks += svcGetSystemTick() - convertStart;
                d->converted++;
            }
            continue;
        }
        start = svcGetSystemTick();
        /* First everything that reads the game's display state, then the
         * rest: the game waits for the reading only (NitroPort_OnFrame). */
        if (d->screens & ENGINE_A) {
            drawA = RenderScreen(0, d->aOnTop, d->stamp);
        }
        if (d->screens & ENGINE_B) {
            drawB = RenderScreen(1, d->aOnTop, d->stamp);
        }
        __atomic_store_n(&d->reading, false, __ATOMIC_RELEASE);
        /* Below the threads it was above while reading, to show what it
         * drew; nothing to show (an unchanged screen): no need, and it
         * would only wait behind them to come back up. Nor for engine A's
         * sprites made again and nothing else (sSpritesOnlyDrawn: the HM
         * cut-in's, every game step): its layers as they were, handing it
         * over is little more than finding them the same (a memcmp of
         * each and the sprites' atlas copied), and below the geometry it
         * waited behind it: in a heavy scene (Cut at the top of Route 215,
         * in the rain, the geometry busy 80% of the time) each picture
         * took 55-60 ms to hand over, the cut-in's steps came 3 to 7 times
         * a second, a log of 2026-11-05. A picture drawn whole still goes
         * below the geometry, as before. */
        /* Nor in the Distortion World an HM's cut-in's picture (its band
         * up): there the geometry's busy half the time even with the
         * player standing still, and each picture, drawn in ~25 ms, waited
         * 25-45 ms behind it to be handed over (~2 ms of work): the cut-in
         * moved 8-12 times a second (a New 3DS log of 2026-12-16). Above
         * it, the cut-in's steps come first and the 3D, still meanwhile,
         * may leave out a scene or two. */
        lowered = d->readPriority != d->priority && (drawA || drawB) &&
                  !(drawA && !drawB && sSpritesOnlyDrawn[0]) &&
                  !(drawA && sBandDrawn && NitroPort_Field30());
        if (lowered) {
            svcSetThreadPriority(CUR_THREAD_HANDLE, d->priority);
        }
        showStart = svcGetSystemTick();
        if (d->screens & ENGINE_A) {
            /* (its screen's newest picture the game's as of this frame:
             * published now, or unchanged; not if no set was free) */
            if ((drawA ? ShowScreen(0, d->aOnTop) : !sMustDraw[OnTop(0, d->aOnTop) ? 0 : 1]) && sRemaster) {
                NitroPort_Compose2DCurrent(OnTop(0, d->aOnTop) ? 0 : 1, d->stamp);
            }
        }
        if (sRemaster && (d->screens & ENGINE_A)) {
            /* (a new 3D scene may be waiting for this frame's 2D) */
            NitroPort_Compose2DDone(d->stamp);
            if (__atomic_load_n(&sGpuWakeReady, __ATOMIC_ACQUIRE)) {
                LightEvent_Signal(&sGpuWake);
            }
        }
        if (d->screens & ENGINE_B) {
            if ((drawB ? ShowScreen(1, d->aOnTop) : !sMustDraw[OnTop(1, d->aOnTop) ? 0 : 1]) && sRemaster) {
                NitroPort_Compose2DCurrent(OnTop(1, d->aOnTop) ? 0 : 1, d->stamp);
            }
        }
        d->drawn += (unsigned)drawA + (unsigned)drawB;
        d->showTicks += svcGetSystemTick() - showStart;
        d->ticks += svcGetSystemTick() - start;
        d->count++;
        /* Back up before it can be handed the next frame: it wakes up
         * reading. */
        if (lowered) {
            svcSetThreadPriority(CUR_THREAD_HANDLE, d->readPriority);
        }
        __atomic_store_n(&d->busy, false, __ATOMIC_RELEASE);
    }
    threadExit(0);
}

/* (The 3D's GPU thread) a 3D image was handed over: the drawer of engine
 * A's screen converts it right away if it has a core of its own (and if
 * it's drawing a frame, once that's done). On core 0 it would take the
 * game's time, for images that may never be shown: it converts when it
 * draws, as before. */
static void DrawersImageHandedOver(void)
{
    int i;

    if (!__atomic_load_n(&sDrawersStarted, __ATOMIC_ACQUIRE)) {
        return;
    }
    for (i = 0; i < sDrawerCount; i++) {
        Drawer *d = &sDrawers[i];

        if ((d->screens & ENGINE_A) && d->core != 0) {
            LightEvent_Signal(&d->go);
        }
    }
}

static uint64_t SystemTick(void)
{
    return svcGetSystemTick();
}

static bool StartDrawer(int screens, s32 priority, s32 readPriority, int core)
{
    Drawer *d = &sDrawers[sDrawerCount];

    memset(d, 0, sizeof(*d));
    LightEvent_Init(&d->go, RESET_ONESHOT);
    d->screens = screens;
    d->core = core;
    d->priority = priority;
    d->readPriority = readPriority;
    /* (core 1: not waited for, the next one is tried instead) */
    d->thread = core == 1 ? threadCreate(DrawerMain, d, 64 * 1024, readPriority, core, false)
                          : CreateThreadPatiently(DrawerMain, d, 64 * 1024, readPriority, core, false);
    if (d->thread == NULL) {
        if (core != 1) {   /* (core 1: the next one tried instead) */
            LogThreadTrouble("drawing", 64 * 1024, readPriority, core);
        }
        return false;
    }
    sDrawerCount++;
    return true;
}

/* New 3DS: engine A's screen (the 3D one) on core 2, engine B's on core 0
 * (below the game and the display thread: the game comes first, and it
 * needs little of the core; in the intro's 2D scenes about a tenth). On
 * core 1, the system's, the program gets 30% of the core: engine B's
 * screen drew 14-25 frames a second there, the intro's lower screen moved
 * in uneven steps, and it took time from the geometry (geometry.txt "core
 * 1" puts both back there). Otherwise both on core 0. Engine A's drawer
 * reads the game's display state (and draws from it) above the geometry
 * there, and hands its picture over below it: the game waits for the
 * reading before its next frame's display work, and behind the geometry
 * (a stretch of up to 25 ms where the maps change) the game waited for it
 * and stepped unevenly (a log of 2026-10-30, Eterna to Route 205); the
 * reading's short when nothing changed (a few of the VRAM's KB). */
static void StartDrawers(s32 priority, bool isNew3ds)
{
    if (isNew3ds && StartDrawer(ENGINE_A, priority, priority - 2, 2)) {
        if (sGeoCore != 1 || !StartDrawer(ENGINE_B, priority + 1, priority - 2, 1)) {
            StartDrawer(ENGINE_B, priority + 2, priority + 2, 0);
        }
    } else {
        StartDrawer(ENGINE_A | ENGINE_B, priority + 1, priority + 1, 0);
    }
    NitroPort_Render2DSetClock(SystemTick);   /* (the [perf] game line's drawing parts) */
    __atomic_store_n(&sDrawersStarted, true, __ATOMIC_RELEASE);
}

static void StopDrawers(void)
{
    int i;

    __atomic_store_n(&sDrawersStarted, false, __ATOMIC_RELEASE);
    for (i = 0; i < sDrawerCount; i++) {
        Drawer *d = &sDrawers[i];

        d->quit = true;
        LightEvent_Signal(&d->go);
        if (R_SUCCEEDED(threadJoin(d->thread, 1000000000ULL))) {
            threadFree(d->thread);
        } else {
            sStopFailed = true;
            NitroPort_Log("A drawing thread didn't stop: quitting without it");
        }
    }
    sDrawerCount = 0;
}

/* ------------------------------------------------------- the map's drawer
 * (the remaster's lower menu: nitro_port_lowermenu.h) The Town Map in the
 * menu's panel drawn off the game's thread: the player walking onto a new
 * square or into a new place, the cursor's and the dots' animations. At
 * the lowest priority, on a core with time to spare: a New 3DS's second
 * (engine A's drawer and the geometry first: the map's a frame or two
 * late at worst), else core 0, after everything there. The game's core
 * only hands it over: walking with the map out costs the game nothing. */
static Thread sMapThread;
static LightEvent sMapGo;
static volatile bool sMapQuit;

static void MapWake(void)
{
    LightEvent_Signal(&sMapGo);
}

static void MapMain(void *arg)
{
    (void)arg;
    CatchCrashes();
    for (;;) {
        LightEvent_Wait(&sMapGo);
        if (__atomic_load_n(&sMapQuit, __ATOMIC_ACQUIRE)) {
            break;
        }
        NitroPort_LowerMenuMapWork();
    }
    threadExit(0);
}

static void StartMapDrawer(s32 priority, bool isNew3ds)
{
    int core = isNew3ds ? 2 : 0;

    if (!sRemaster) {
        return;   /* (no menu without the remaster's compositor) */
    }
    LightEvent_Init(&sMapGo, RESET_ONESHOT);
    __atomic_store_n(&sMapQuit, false, __ATOMIC_RELEASE);
    sMapThread = CreateThreadPatiently(MapMain, NULL, 32 * 1024, priority + 4, core, false);
    if (sMapThread == NULL) {
        NitroPort_Log("[lowermenu] couldn't start the map's drawer: the game's thread draws the map");
        LogThreadTrouble("map", 32 * 1024, priority + 4, core);
        return;
    }
    NitroPort_LowerMenuSetMapWorker(MapWake);
}

static void StopMapDrawer(void)
{
    if (sMapThread == NULL) {
        return;
    }
    /* (the worker left set: a map handed over meanwhile isn't drawn, rather
     * than drawn on the game's thread while the drawer may be too) */
    __atomic_store_n(&sMapQuit, true, __ATOMIC_RELEASE);
    LightEvent_Signal(&sMapGo);
    if (R_SUCCEEDED(threadJoin(sMapThread, 1000000000ULL))) {
        threadFree(sMapThread);
    } else {
        sStopFailed = true;
        NitroPort_Log("The map's drawer didn't stop: quitting without it");
    }
    sMapThread = NULL;
}

static bool DrawersBusy(void)
{
    int i;

    for (i = 0; i < sDrawerCount; i++) {
        if (__atomic_load_n(&sDrawers[i].busy, __ATOMIC_ACQUIRE)) {
            return true;
        }
    }
    return false;
}

/* Before the program draws on the screens itself (the log): wait until the
 * drawing threads are done with them. */
static void WaitForDrawing(void)
{
    int i;

    for (i = 0; i < sDrawerCount; i++) {
        if (threadGetCurrent() == sDrawers[i].thread) {
            return;   /* (a drawing thread itself crashed) */
        }
    }
    u64 start = svcGetSystemTick();

    /* (the GPU's frame: a second at most, should its queue have stopped) */
    while (DrawersBusy() ||
           (sRemaster && (__atomic_load_n(&sComposing, __ATOMIC_ACQUIRE) ||
                          (NitroPort_ComposeGpuBusy() && svcGetSystemTick() - start < SYSCLOCK_ARM11)))) {
        svcSleepThread(500000LL);
    }
}

/* The HOME menu (or a system applet) is about to take the screens and
 * the GPU (libctru calls this from aptMainLoop, on whichever thread called
 * it, before it hands them over), or has given them back. Nothing of ours
 * may use the GPU in between: a frame sent then never finishes, and the
 * thread waiting for it would wait for ever (and closing the program from
 * the HOME menu with it). So: stop the drawing first, and wait (at most a
 * second) for what's being drawn; then, back, draw everything again. */
static aptHookCookie sAptHook;

static bool sAptHome, sAptAsleep;   /* (the hook's own: one thread calls it) */

static void OnAptEvent(APT_HookType type, void *param)
{
    (void)param;
    if (type == APTHOOK_ONSUSPEND || type == APTHOOK_ONSLEEP || type == APTHOOK_ONEXIT) {
        u64 start = svcGetSystemTick();
        bool settled;

        if (type == APTHOOK_ONEXIT) {
            __atomic_store_n(&sQuitting, true, __ATOMIC_SEQ_CST);
        } else if (type == APTHOOK_ONSUSPEND) {
            sAptHome = true;
        } else {
            sAptAsleep = true;
        }
        __atomic_store_n(&sSuspended, true, __ATOMIC_SEQ_CST);
        /* Nothing more onto the LCD (the HOME menu's now), and what was
         * waiting for its V-blank dropped. */
        if (sRemaster) {
            NitroPort_ComposeHold(1);
        }
        /* (and the frame the GPU was given last: it goes on with it after
         * the display thread's done) */
        while ((__atomic_load_n(&sComposing, __ATOMIC_SEQ_CST) || DrawersBusy() ||
                (sRemaster && NitroPort_ComposeGpuBusy())) &&
               svcGetSystemTick() - start < SYSCLOCK_ARM11) {
            svcSleepThread(1000000LL);
        }
        settled = !__atomic_load_n(&sComposing, __ATOMIC_SEQ_CST) && !DrawersBusy() &&
                  !(sRemaster && NitroPort_ComposeGpuBusy());
        NitroPort_CardFlush();   /* (the save's file whole, should the 3DS go off from here) */
        NitroPort_Log("[apt] %s: drawing stopped%s (%.0f ms)",
                      type == APTHOOK_ONEXIT ? "closing" : type == APTHOOK_ONSLEEP ? "going to sleep"
                                                                                  : "the HOME menu",
                      settled ? "" : " (still busy after a second)",
                      (double)(svcGetSystemTick() - start) * 1000.0 / SYSCLOCK_ARM11);
    } else if (type == APTHOOK_ONRESTORE || type == APTHOOK_ONWAKEUP) {
        if (type == APTHOOK_ONRESTORE) {
            sAptHome = false;
        } else {
            sAptAsleep = false;
        }
        /* (woken up in the HOME menu: still the HOME menu's screens) */
        if (__atomic_load_n(&sQuitting, __ATOMIC_SEQ_CST) || sAptHome || sAptAsleep) {
            return;
        }
        NitroPort_Log("[apt] back to the game");
        sMustDraw[0] = true;
        sMustDraw[1] = true;
        __atomic_store_n(&sComposeForce, true, __ATOMIC_RELEASE);
        if (sRemaster) {
            NitroPort_ComposeHold(0);
        }
        __atomic_store_n(&sSuspended, false, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&sGpuWakeReady, __ATOMIC_ACQUIRE)) {
            LightEvent_Signal(&sGpuWake);
        }
    }
}

/* Any drawing thread, on whichever core, still reading the game's display
 * state. */
static bool DrawersStillReading(void)
{
    int i;

    for (i = 0; i < sDrawerCount; i++) {
        if (__atomic_load_n(&sDrawers[i].reading, __ATOMIC_ACQUIRE)) {
            return true;
        }
    }
    return false;
}

/* Hand this frame to every drawing thread that's free; the others leave
 * it out. new3dOnly: only to the one with engine A's screen, and only if
 * a 3D image came out since it was last handed one. Whether any drawing
 * thread was handed it. */
static bool DrawFrame(bool new3dOnly)
{
    u32 images = NitroPort_Gx3dImageCount();
    int i;
    bool any = false;

    if (new3dOnly && sRemaster) {
        return false;   /* (the display thread draws each new 3D scene itself) */
    }
    if (__atomic_load_n(&sSuspended, __ATOMIC_SEQ_CST)) {
        return false;   /* (the HOME menu has the screens) */
    }
    /* (the remaster: the frame's lines each V-blank, whether a drawer takes
     * the frame or not, before the frame's notes below (its band of lines),
     * as the DS's H-blank effects run every frame; the drawers draw from
     * their own copies. Taken only when a drawer took the frame, the upper
     * one busy every other frame after a map change, a band's lines were
     * noted a frame or more late, the first of them as no band: walking out
     * of a building, the band's picture showed whole at full brightness for
     * five frames, then the band from two thirds open, a video of
     * 2026-10-31. The PC runner takes them every frame.) */
    if (sRemaster) {
        (void)NitroPort_HBlankLinesOnce();
        NitroPort_Compose2DOffered(NitroPort_ComposeVBlanks());
    }
    /* (a battle's start in the field: each line's 3D scroll and windows in
     * this frame, whether a drawer takes it or not, once a V-blank: its
     * slices and their edges drawn by the compositor go with them; before
     * the frame's note below, which the compositor waits for) */
    if (sRemaster && NitroPort_FieldEffect() && __atomic_load_n(&sStretchShown, __ATOMIC_ACQUIRE)) {
        static NitroLineSpans lines;
        static u32 notedStamp;
        u32 stamp = NitroPort_ComposeVBlanks();

        if (stamp != notedStamp) {
            NitroPort_Render2DLineSpansNow(1, &lines);
            NitroPort_ComposeNoteLines(stamp, NitroPort_Gx3dSwapsMade(), &lines);
            notedStamp = stamp;
        }
    }
    for (i = 0; i < sDrawerCount; i++) {
        Drawer *d = &sDrawers[i];

        if (new3dOnly && (!(d->screens & ENGINE_A) || d->images == images)) {
            continue;
        }
        any |= !__atomic_load_n(&d->busy, __ATOMIC_ACQUIRE);
    }
    if (sRemaster && (NitroPort_ComposeDrawsBgs() || NitroPort_ComposeDrawsSigns())) {
        /* (the scrolls of this frame, whether a drawer takes it or not:
         * the weather's BG drawn by the compositor goes with them, and the
         * place name sign, with what it shows in this frame) */
        uint16_t ofs[8];
        int32_t fine[8];
        uint32_t signContent = 0;
        int sign = NitroPort_ComposeDrawsSigns() ? NitroPort_Render2DSignNow(&signContent) : -1;

        NitroPort_Render2DBgOffsetsFine(ofs, fine);
        NitroPort_ComposeNoteBgOffsets(NitroPort_ComposeVBlanks(), NitroPort_Gx3dSwapsMade(), fine, sign, signContent);
    }
    /* (the HM cut-in's sprites drawn by the compositor: where they are
     * in this frame, whether a drawer takes it or not, once a V-blank) */
    if (sRemaster && NitroPort_GpuSprites() && NitroPort_ComposeDrawsObjs()) {
        static NitroGpuObj objs[NITRO_GPU_OBJ_MAX];
        static u32 notedStamp;
        u32 stamp = NitroPort_ComposeVBlanks();
        int n;

        if (stamp != notedStamp && (n = NitroPort_Render2DObjPlaces(0, objs, NITRO_GPU_OBJ_MAX)) >= 0) {
            NitroPort_ComposeNoteObjs(stamp, NitroPort_Gx3dSwapsMade(), objs, n);
            notedStamp = stamp;
        }
    }
    /* (engine A's master brightness and a circle fade drawn by the
     * compositor, in this frame: halfway in the in-between frames) */
    if (sRemaster) {
        static u32 notedStamp;
        u32 stamp = NitroPort_ComposeVBlanks();
        int x = 0, y = 0, r = 0;

        if (stamp != notedStamp) {
            int on = NitroPort_Render2DCircleNow(0, &x, &y, &r);

            NitroPort_ComposeNoteFrame(stamp, NitroPort_Gx3dSwapsMade(), (int)NitroPort_Render2DMasterBright(0, 0), on,
                                       x, y, r);
            notedStamp = stamp;
        }
    }
    if (!any) {
        return false;
    }
    /* (the frame's lines, for an H-blank effect: the battles' start, a
     * wavy screen; nothing without one. Once a V-blank. Without the
     * remaster the drawers read the live ones: not while one still does;
     * then if an effect's on, the frame waits for a later DrawFrame (the
     * last V-blank's lines would be drawn: its scroll, its windows), else
     * it's drawn with the frame's registers, as the lines last were) */
    if (!sRemaster && NitroPort_HBlankLinesDue() && DrawersStillReading()) {
        if (NitroPort_LineRegsActive()) {
            return false;
        }
    } else {
        (void)NitroPort_HBlankLinesOnce();
    }
    sAOnTop = NitroPort_EngineAOnTop() != 0;
    for (i = 0; i < sDrawerCount; i++) {
        Drawer *d = &sDrawers[i];

        if (new3dOnly && (!(d->screens & ENGINE_A) || d->images == images)) {
            continue;
        }
        if (!__atomic_load_n(&d->busy, __ATOMIC_ACQUIRE)) {
            d->aOnTop = sAOnTop;
            d->stamp = NitroPort_ComposeVBlanks();
            d->images = images;
            /* What it draws from, as it is now (a few KB): the game's next
             * frame doesn't get mixed in, however long it takes. */
            if (sRemaster) {
                if (d->screens & ENGINE_A) {
                    NitroPort_Render2DTakeState(0);
                    NitroPort_Compose2DHanded(d->stamp);
                }
                if (d->screens & ENGINE_B) {
                    NitroPort_Render2DTakeState(1);
                }
            }
            __atomic_store_n(&d->reading, true, __ATOMIC_RELEASE);
            __atomic_store_n(&d->busy, true, __ATOMIC_RELEASE);
            LightEvent_Signal(&d->go);
        }
    }
    return true;
}

/* A drawing thread on a core of its own still reading the game's display
 * state. (One on core 0, the game's, only runs while the game waits: the
 * game waiting for it as well would make it as slow as both together.) */
static bool DrawersReading(void)
{
    int i;

    for (i = 0; i < sDrawerCount; i++) {
        if (sDrawers[i].core != 0 && __atomic_load_n(&sDrawers[i].reading, __ATOMIC_ACQUIRE)) {
            return true;
        }
    }
    return false;
}

/* Until no drawing thread is reading the game's display state any more,
 * for at most max ticks (a drawer far behind doesn't hold the game up
 * for longer than that). */
static void WaitForReading(u64 max)
{
    u64 start = svcGetSystemTick();

    while (DrawersReading() && svcGetSystemTick() - start < max) {
        svcSleepThread(100000LL);
    }
}

/* Halts (NitroPort_OnFrame) since the game last said its V-blank work was
 * done: 0 or 1 in its main loop (one halt a frame, or two at 30 frames a
 * second), more where it waits for V-blank in a loop of its own. */
static unsigned sHaltsSinceVBlankWork = 2;

/* The game is done with what it changes after V-blank (patches/
 * pokeplatinum/0011): the display is as the DS shows it this frame, and
 * the game won't change much of it until the next V-blank. Draw it. */
/* The options page's SPEED (nitro_port_options.h): game frames for each
 * one shown, in halves (2: 1x, 3: 1.5x, 4: 2x, 6: 3x, 8: 4x). The frames
 * between aren't drawn or waited for; the music keeps its own clock (the
 * sound is mixed by the audio thread, port_snd.c). sFrameShown: this
 * frame's (NitroPort_OnFrame decides, its V-blank work follows). */
static bool sFrameShown = true;
/* A frame shown since the game's last V-blank work: drawn after the next.
 * (Faster than 1x a frame shown needn't be one followed by V-blank work:
 * in the field, at 30 frames a second, the game halts twice for each, and
 * at 4x every fourth halt fell on the one without: nothing drawn at all,
 * the screens left as they were while the game went on, 2026-10-25.) */
static bool sDrawPending = true;

static int SpeedHalves(void)
{
    static const u8 halves[5] = { 2, 3, 4, 6, 8 };
    int speed = NitroPort_Option(NITRO_OPT_SPEED);

    /* (1x where the game holds it there: the battle's menus) */
    if (NitroPort_SpeedHeld()) {
        return 2;
    }
    return speed >= 0 && speed < 5 ? halves[speed] : 2;
}

/* (the halts shown are counted in nitro_port_speed.h's, which also says
 * which of the field's frames make their 3D scene) */
static bool SpeedFrameShown(void)
{
    return NitroPort_SpeedHalt(SpeedHalves()) != 0;
}

/* A frame of the game's that won't be shown, faster than 1x: its 3D scene
 * is left out (the field doesn't send its ground or buildings in it either,
 * NitroPort_FieldSceneWanted). With the geometry on its thread and the
 * remaster's display: there the scene before stays on the screen. */
static void LeaveOutUnwantedScene(void)
{
    NitroPort_Gx3dLeaveOut(!NitroPort_SpeedSceneWanted());
}

void NitroPort_VBlankWorkDone(void)
{
    sHaltsSinceVBlankWork = 0;
    /* (a frame of the game's begins here: the scene before's SWAP_BUFFERS
     * was sent ahead of the halt this follows, and this frame's commands
     * and its SWAP_BUFFERS are all still to come: left out whole, or not) */
    NitroPort_SpeedFrameBegins(sRemaster && sGeoThread != NULL);
    LeaveOutUnwantedScene();
    /* (pending till a drawer takes it: all busy, the next V-blank work
     * tries again) */
    if (!sShowLog && !sScreensDirty && sDrawPending && DrawFrame(false)) {
        sDrawPending = false;
    }
}

/* ---------------------------------------------------------------- pacing */

/* The DS's (and the 3DS's) frame: 59.83 a second. */
#define FRAME_TICKS ((u64)(SYSCLOCK_ARM11 / 59.8261))

static u64 sDeadline;        /* when the current frame should be done */
static u64 sFrameExit;       /* when the last NitroPort_OnFrame returned */

/* For the [perf] line. */
static u64 sPerfStart;            /* the first frame counted */
static u64 sPerfGameTicks;        /* in the game's own code */
static u64 sPerfReadWaitTicks;    /* waiting for drawers to finish reading */
static unsigned sPerfFrames;
static u64 sPerfSoundTicks, sPerfSoundSamples;
static u64 sPerfGpuTicks;
static unsigned sPerfGpuScenes, sPerfGpuTriangles, sPerfGpuDroppedTriangles;

static void PerfFrame(u64 enter)
{
    u64 now = svcGetSystemTick();
    double seconds, perFrame;
    u64 soundTicks, soundSamples, gpuTicks;
    unsigned gpuScenes, gpuTriangles, gpuDroppedTriangles;
    char drawing[640];
    int i, used = 0;

    if (sPerfStart == 0) {
        sPerfStart = now;
        sPerfReadWaitTicks = 0;
        sPerfSoundTicks = sSoundMixTicks;
        sPerfSoundSamples = sSoundMixSamples;
        sPerfGpuTicks = sGpuTicks;
        sPerfGpuScenes = __atomic_load_n(&sGpuScenes,__ATOMIC_RELAXED);
        sPerfGpuTriangles = __atomic_load_n(&sGpuTriangles,__ATOMIC_RELAXED);
        sPerfGpuDroppedTriangles = __atomic_load_n(&sGpuDroppedTriangles,__ATOMIC_RELAXED);
        for (i = 0; i < sDrawerCount; i++) {
            sDrawers[i].ticks = 0;
            sDrawers[i].showTicks = 0;
            sDrawers[i].count = 0;
        }
        return;
    }
    if (sFrameExit != 0) {
        sPerfGameTicks += enter - sFrameExit;
    }
    sPerfFrames++;
    if (sPerfFrames < 120) {
        return;
    }

    seconds = (double)(now - sPerfStart) / SYSCLOCK_ARM11;
    perFrame = 1000.0 / SYSCLOCK_ARM11 / sPerfFrames;
    drawing[0] = 0;
    for (i = 0; i < sDrawerCount; i++) {
        Drawer *d = &sDrawers[i];
        unsigned count = d->count, registers = 0, vram = 0, spritesOnly = 0, unseen = 0, r, v;
        char why[256] = "";

        /* (the remaster: why its pictures were drawn again) */
        if (sRemaster && (d->screens & ENGINE_A)) {
            NitroPort_Render2DChangeStats(0, &r, &v);
            registers += r;
            vram += v;
            spritesOnly += NitroPort_Render2DSpritesOnly(0);
            unseen += NitroPort_Render2DObjTilesUnseen(0);
        }
        if (sRemaster && (d->screens & ENGINE_B)) {
            NitroPort_Render2DChangeStats(1, &r, &v);
            registers += r;
            vram += v;
            unseen += NitroPort_Render2DObjTilesUnseen(1);
        }
        if (registers + vram) {
            /* (and of those, the sprites alone made again: the picture kept;
             * and the OBJ VRAM changed only outside the tiles of the sprites
             * shown, which the check used to leave out) */
            snprintf(why, sizeof(why),
                     ": %.1f for registers, palettes or sprites, %.1f for VRAM (%.1f outside the shown sprites' "
                     "tiles); %.1f the sprites only",
                     registers / seconds, vram / seconds, unseen / seconds, spritesOnly / seconds);
        }
        /* (the remaster's engine A: of its time a frame, finding out if the
         * picture changed, drawing it, and of that the HM cut-in's sprites) */
        if (sRemaster && (d->screens & ENGINE_A) && count) {
            uint64_t checking, drawingTicks, sprites;
            size_t len = strlen(why);

            NitroPort_Render2DTimes(0, &checking, &drawingTicks, &sprites);
            snprintf(why + len, sizeof(why) - len, "; a frame %.1f ms checking, %.1f drawing (%.1f sprites)",
                     (double)checking * 1000.0 / SYSCLOCK_ARM11 / count, (double)drawingTicks * 1000.0 / SYSCLOCK_ARM11 / count,
                     (double)sprites * 1000.0 / SYSCLOCK_ARM11 / count);
        }
        used += snprintf(drawing + used, sizeof(drawing) - (size_t)used,
                         "%s%s %.1f/s (%.1f/s new%s), %.1f ms, %.1f of it handing over (core %d)", i ? "; " : "",
                         d->screens == (ENGINE_A | ENGINE_B) ? "both screens"
                         : (d->screens == ENGINE_A) == sAOnTop ? "upper" : "lower",
                         count / seconds, d->drawn / seconds, why,
                         count ? (double)d->ticks * 1000.0 / SYSCLOCK_ARM11 / count : 0.0,
                         count ? (double)d->showTicks * 1000.0 / SYSCLOCK_ARM11 / count : 0.0, d->core);
        if (used >= (int)sizeof(drawing)) {
            break;
        }
        d->ticks = 0;
        d->showTicks = 0;
        d->count = 0;
        d->drawn = 0;
    }
    soundTicks = sSoundMixTicks - sPerfSoundTicks;
    soundSamples = sSoundMixSamples - sPerfSoundSamples;
    gpuTicks = sGpuTicks;
    gpuScenes = __atomic_load_n(&sGpuScenes,__ATOMIC_RELAXED);
    gpuTriangles = __atomic_load_n(&sGpuTriangles,__ATOMIC_RELAXED);
    gpuDroppedTriangles = __atomic_load_n(&sGpuDroppedTriangles,__ATOMIC_RELAXED);
    {
        static u64 lastBuild, lastWait, lastPublish, lastGeoBusy, lastTexTexels, lastTexTicks;
        static uint32_t lastGeoScenes, lastGeoSkipped, lastGeoWakeups;
        uint32_t geoWakeups;
        uint64_t geoLongest;
        static u32 lastTexConverted;
        u64 build, wait, publish, texTexels, texTicks;
        u32 texConverted;
        uint64_t geoBusy;
        uint32_t geoScenes, geoSkipped;
        unsigned scenes = gpuScenes - sPerfGpuScenes;
        NitroPort_PicaTimes(&build, &wait, &publish);
        NitroPort_PicaTextureStats(&texConverted, &texTexels, &texTicks);
        NitroPort_Gx3dThreadStats(&geoBusy, &geoScenes, &geoSkipped);
        NitroPort_Gx3dThreadWakeups(&geoWakeups, &geoLongest);
        if (sGeoThread && geoScenes != lastGeoScenes) {
            double busy = (double)(geoBusy - lastGeoBusy) / SYSCLOCK_ARM11;
            static uint32_t lastGeoSame, lastGeoSpeed;
            uint32_t geoSame = NitroPort_Gx3dSameScenesLeftOut();
            /* (the frames not shown faster than 1x: left out by the game's
             * thread, not for the geometry's time) */
            uint32_t geoSpeed = NitroPort_Gx3dSpeedScenesLeftOut();
            NitroPort_Log("[perf] geometry (core %d): %.1f scenes/s, %.1f left out/s (%.1f as the same, %.1f not shown at this speed); %.1f ms/scene, busy %.0f%% of the time; woken %.0f times/scene, longest stretch %.1f ms",
                          sGeoCore, (geoScenes - lastGeoScenes) / seconds,
                          (geoSkipped - lastGeoSkipped) / seconds, (geoSame - lastGeoSame) / seconds,
                          (geoSpeed - lastGeoSpeed) / seconds,
                          busy * 1000.0 / (geoScenes - lastGeoScenes), 100.0 * busy / seconds,
                          (double)(geoWakeups - lastGeoWakeups) / (geoScenes - lastGeoScenes),
                          (double)geoLongest * 1000.0 / SYSCLOCK_ARM11);
            lastGeoSame = geoSame;
            lastGeoSpeed = geoSpeed;
            {
                // (where the geometry's time goes: ending scenes, and the
                // vertices it worked out a scene)
                static uint64_t lastSwapTicks;
                static uint32_t lastVertices, lastPolygons, lastSkipped;
                uint64_t swapTicks;
                uint32_t vertices, polygons, skippedVertices, n = geoScenes - lastGeoScenes;
                NitroPort_Gx3dThreadWork(&swapTicks, &vertices, &polygons, &skippedVertices);
                static uint64_t lastMidTicks, lastMatchTicks;
                static uint32_t lastMidsLeftOut;
                uint64_t midTicks, matchTicks;
                uint32_t midsLeftOut;
                NitroPort_Gx3dMidWork(&midTicks, &matchTicks, &midsLeftOut);
                NitroPort_Log("[perf] geometry's work: %.1f ms/scene ending scenes (%.1f of it the in-between scene, %.1f of that matching; %.1f in-between scenes left out/s, behind); %u vertices a scene sent, %u of them out of the view (not worked out), %u polygons",
                              (double)(swapTicks - lastSwapTicks) * 1000.0 / SYSCLOCK_ARM11 / n,
                              (double)(midTicks - lastMidTicks) * 1000.0 / SYSCLOCK_ARM11 / n,
                              (double)(matchTicks - lastMatchTicks) * 1000.0 / SYSCLOCK_ARM11 / n, (midsLeftOut - lastMidsLeftOut) / seconds,
                              (vertices - lastVertices) / n, (skippedVertices - lastSkipped) / n, (polygons - lastPolygons) / n);
                lastMidTicks = midTicks;
                lastMatchTicks = matchTicks;
                lastMidsLeftOut = midsLeftOut;
                {
                    // (the in-between scenes' matching, in its parts)
                    static uint64_t lastPart[4];
                    static uint32_t lastPolys, lastSearched, lastScanned;
                    uint64_t part[4];
                    uint32_t polys, searched, scanned;
                    double ms[4];
                    int k;
                    NitroPort_Gx3dMatchWork(part, &polys, &searched, &scanned);
                    for (k = 0; k < 4; k++) {
                        ms[k] = (double)(part[k] - lastPart[k]) * 1000.0 / SYSCLOCK_ARM11 / n;
                        lastPart[k] = part[k];
                    }
                    NitroPort_Log("[perf] in-between matching: %.1f ms/scene in order, %.1f the motion, %.1f by where they are, %.1f one each; %u polygons a scene, %u searched for (%u places looked at)",
                                  ms[0], ms[1], ms[2], ms[3], (polys - lastPolys) / n, (searched - lastSearched) / n, (scanned - lastScanned) / n);
                    lastPolys = polys;
                    lastSearched = searched;
                    lastScanned = scanned;
                }
                lastSwapTicks = swapTicks;
                lastVertices = vertices;
                lastPolygons = polygons;
                lastSkipped = skippedVertices;
            }
        }
        lastGeoWakeups = geoWakeups;
        lastGeoBusy = geoBusy;
        lastGeoScenes = geoScenes;
        lastGeoSkipped = geoSkipped;
        if (scenes && !sRemaster) {
            /* Images the 3D screen's drawer converted between frames (the
             * rest it converts when it draws them). */
            unsigned converted = 0;
            double convertMs = 0.0;

            for (i = 0; i < sDrawerCount; i++) {
                Drawer *d = &sDrawers[i];

                if (d->screens & ENGINE_A) {
                    converted = d->converted;
                    convertMs = converted ? (double)d->convertTicks * 1000.0 / SYSCLOCK_ARM11 / converted : 0.0;
                    d->converted = 0;
                    d->convertTicks = 0;
                }
            }
            /* Edge marking: images outlined, and the pixels outlined. */
            static uint32_t lastEdgeImages, lastEdgePixels;
            uint32_t edgeImages, edgePixels;
            char outlines[64] = "";

            NitroPort_Gx3dEdgeStats(&edgeImages, &edgePixels);
            if (edgeImages != lastEdgeImages) {
                snprintf(outlines, sizeof(outlines), "; outlines %.0f pixels/image",
                         (double)(edgePixels - lastEdgePixels) / (edgeImages - lastEdgeImages));
            }
            lastEdgeImages = edgeImages;
            lastEdgePixels = edgePixels;
            NitroPort_Log("[perf] 3D: %.1f scenes/s; per scene %.1f ms building (textures: %.2f decoded, %.0f texels, %.1f ms), %.1f ms GPU and copy, %.1f ms handing over; converted by the 3D screen's drawer, %.1f/s between frames (%.1f ms each)%s",
                          scenes / seconds,
                          (double)(build - lastBuild) * 1000.0 / SYSCLOCK_ARM11 / scenes,
                          (double)(texConverted - lastTexConverted) / scenes,
                          (double)(texTexels - lastTexTexels) / scenes,
                          (double)(texTicks - lastTexTicks) * 1000.0 / SYSCLOCK_ARM11 / scenes,
                          (double)(wait - lastWait) * 1000.0 / SYSCLOCK_ARM11 / scenes,
                          (double)(publish - lastPublish) * 1000.0 / SYSCLOCK_ARM11 / scenes,
                          converted / seconds, convertMs, outlines);
        }
        lastBuild = build;
        lastWait = wait;
        lastPublish = publish;
        lastTexConverted = texConverted;
        lastTexTexels = texTexels;
        lastTexTicks = texTicks;
    }
    if (sRemaster) {
        static ComposeStats last;
        static u32 lastMade, lastTex;
        static u64 lastTexTicks;
        ComposeStats now;
        u32 frames, published, timed, made, madeScenes, tex;
        u64 texTexels, texTicks;
        float cmdPeak;
        unsigned cmdCut;

        NitroPort_ComposeStats(&now);
        NitroPort_PicaTextureStats(&tex, &texTexels, &texTicks);
        NitroPort_Gx3dThreadStats(NULL, &made, NULL);
        madeScenes = made - lastMade;
        lastMade = made;
        NitroPort_PicaCmdStats(&cmdPeak, &cmdCut);
        frames = now.frames - last.frames;
        published = now.published - last.published;
        timed = now.timed - last.timed;
        NitroPort_Log("[perf] display: %.1f frames/s drawn (%.1f with a new 3D scene, %.1f in between, of %.1f scenes/s; %u scenes not shown), each %.1f ms building + %.1f ms GPU (drawn while the next is built: %.1f ms waited); %.0f%% in stereo (%.0f%% of it with outlines), %.0f%% drawn 2x2, %.0f%% 2x1; 3D textures converted %u (%.1f ms each); 2D published %.1f/s, %.1f ms each; 3D shown %d V-blanks after the game made it, %u late (%u in-between); GPU command list %.0f%% full at most, %u draws cut; "
                      "the picture behind the 3D one colour (painted by the clear) on %.1f screens a frame",
                      frames / seconds, timed / seconds, (double)(now.midFrames - last.midFrames) / seconds,
                      madeScenes / seconds,
                      (unsigned)(now.dropped - last.dropped),
                      frames ? (double)(now.cpuTicks - last.cpuTicks) * 1000.0 / SYSCLOCK_ARM11 / frames : 0.0,
                      frames ? (double)(now.gpuTicks - last.gpuTicks) * 1000.0 / SYSCLOCK_ARM11 / frames : 0.0,
                      frames ? (double)(now.waitTicks - last.waitTicks) * 1000.0 / SYSCLOCK_ARM11 / frames : 0.0,
                      frames ? 100.0 * (now.stereo - last.stereo) / frames : 0.0,
                      now.stereo != last.stereo ? 100.0 * (now.stereoEdges - last.stereoEdges) / (now.stereo - last.stereo)
                                                : 0.0,
                      frames ? 100.0 * (now.smooth - last.smooth) / frames : 0.0,
                      frames ? 100.0 * (now.smoothHalf - last.smoothHalf) / frames : 0.0,
                      (unsigned)(tex - lastTex),
                      tex != lastTex ? (double)(texTicks - lastTexTicks) * 1000.0 / SYSCLOCK_ARM11 / (tex - lastTex) : 0.0,
                      published / seconds,
                      published ? (double)(now.publishTicks - last.publishTicks) * 1000.0 / SYSCLOCK_ARM11 / published : 0.0,
                      now.lag, (unsigned)(now.late - last.late), (unsigned)(now.midLate - last.midLate),
                      (double)cmdPeak * 100.0, cmdCut,
                      frames ? (double)(now.underFills - last.underFills) / frames : 0.0);
        last = now;
        lastTex = tex;
        lastTexTicks = texTicks;
        {
            float pruneMs, a, d;
            unsigned runs, fails;

            NitroPort_PicaPruneStats(&pruneMs, &runs, &fails, &a, &d);
            if (runs) {
                NitroPort_Log("[perf] outlines: %.0f%% of the polygons drawn in the moved passes, %.0f%% in the "
                              "outlines drawn; worked out %.1f times/s, %.2f ms each%s",
                              (double)a, (double)d, runs / seconds, (double)pruneMs,
                              fails ? " (some times not: every polygon drawn then)" : "");
            }
        }
    }
    NitroPort_Log("[perf] game %.1f frames/s, %.1f ms/frame (%.1f waiting for drawing); drawn: %s; 3D %.1f ms/scene, %u triangles/scene, %u dropped/scene (core %d); sound %.0f%% of core 0, %u underruns",
                  sPerfFrames / seconds, (double)sPerfGameTicks * perFrame,
                  (double)sPerfReadWaitTicks * perFrame, drawing,
                  gpuScenes>sPerfGpuScenes
                    ? (double)(gpuTicks-sPerfGpuTicks)*1000.0/SYSCLOCK_ARM11/
                      (gpuScenes-sPerfGpuScenes):0.0,
                  gpuScenes>sPerfGpuScenes
                    ? (gpuTriangles-sPerfGpuTriangles)/(gpuScenes-sPerfGpuScenes):0u,
                  gpuScenes>sPerfGpuScenes
                    ? (gpuDroppedTriangles-sPerfGpuDroppedTriangles)/
                      (gpuScenes-sPerfGpuScenes):0u,
                  sGpuCore,
                  soundSamples ? 100.0 * ((double)soundTicks / SYSCLOCK_ARM11) / ((double)soundSamples / 32768.0) : 0.0,
                  sSoundUnderruns);
    {
        /* every fifth time: the memory left */
        static unsigned memoryLines;
        if (sRemaster && memoryLines++ % 5 == 0) {
            NitroPort_PicaLogMemory();
        }
    }
    sPerfStart = now;
    sPerfGameTicks = 0;
    sPerfReadWaitTicks = 0;
    sPerfFrames = 0;
    sPerfSoundTicks = sSoundMixTicks;
    sPerfSoundSamples = sSoundMixSamples;
    sPerfGpuTicks = gpuTicks;
    sPerfGpuScenes = gpuScenes;
    sPerfGpuTriangles = gpuTriangles;
    sPerfGpuDroppedTriangles = gpuDroppedTriangles;
}

/* Once a frame, from the game's idle thread (NitroPort_Halt): hand the
 * frame to the drawing threads, wait for the 3DS's V-blank, read the
 * buttons. */
/* A frame that took long, in the log with where its time went: the game's
 * own work (of which its file reads, and its waits for the geometry
 * thread), or the port's between frames. For the stalls the [perf] lines
 * only average over two seconds (going between a route and a town). */
#define STALL_GAME_MS 34.0   /* (more than a scene's time at 30 a second: a scene missed) */
#define STALL_PORT_MS 50.0
static double TicksMs(u64 ticks)
{
    return (double)ticks * 1000.0 / SYSCLOCK_ARM11;
}

/* How long one read of the data pack takes the SD card, once at the start
 * (before anything of it is in memory): 8 KB at four places, straight
 * through the 3DS's file service and through stdio (as the pack is read),
 * and 64 KB once. On a New 3DS each read in the game took ~35 ms whatever
 * its size (a log of 2026-12-15); this says whether that's the card, the
 * place in the file, or the way it's read. */
static void LogSdReadTimes(void)
{
    static u8 buf[64 * 1024] __attribute__((aligned(32)));
    double direct[4] = {0}, viaStdio[4] = {0}, big = 0;
    FS_Archive sdmc;
    Handle file;
    u64 size = 0;
    FILE *f;
    int i;

    if (R_FAILED(FSUSER_OpenArchive(&sdmc, ARCHIVE_SDMC, fsMakePath(PATH_EMPTY, "")))) {
        return;
    }
    if (R_FAILED(FSUSER_OpenFile(&file, sdmc, fsMakePath(PATH_ASCII, "/3ds/pokeplatinum/platinum3ds.pak"),
                                 FS_OPEN_READ, 0))) {
        FSUSER_CloseArchive(sdmc);
        return;
    }
    if (R_FAILED(FSFILE_GetSize(file, &size)) || size < (u64)8 << 20) {
        FSFILE_Close(file);
        FSUSER_CloseArchive(sdmc);
        return;
    }
    for (i = 0; i < 4; i++) {
        u32 got = 0;
        u64 at = (size / 5 * (u64)(i + 1)) & ~(u64)0xFFF;
        u64 start = svcGetSystemTick();

        FSFILE_Read(file, &got, at, buf, 8192);
        direct[i] = TicksMs(svcGetSystemTick() - start);
    }
    {
        u32 got = 0;
        u64 start = svcGetSystemTick();

        FSFILE_Read(file, &got, (size / 10) & ~(u64)0xFFF, buf, sizeof(buf));
        big = TicksMs(svcGetSystemTick() - start);
    }
    FSFILE_Close(file);
    FSUSER_CloseArchive(sdmc);
    f = fopen(PAK_PATH, "rb");
    if (f != NULL) {
        (void)setvbuf(f, NULL, _IONBF, 0);
        for (i = 0; i < 4; i++) {
            long at = (long)(((size / 5 * (u64)(i + 1)) + ((u64)1 << 20)) & ~(u64)0xFFF);
            u64 start = svcGetSystemTick();

            if (fseek(f, at, SEEK_SET) == 0) {
                (void)fread(buf, 1, 8192, f);
            }
            viaStdio[i] = TicksMs(svcGetSystemTick() - start);
        }
        fclose(f);
    }
    NitroPort_Log("[perf] SD card, one read of the data pack: 8 KB at 20/40/60/80%%: %.1f %.1f %.1f %.1f ms "
                  "(file service), %.1f %.1f %.1f %.1f ms (stdio); 64 KB %.1f ms",
                  direct[0], direct[1], direct[2], direct[3],
                  viaStdio[0], viaStdio[1], viaStdio[2], viaStdio[3], big);
}

static void NoteGameStall(u64 enter)
{
    static uint32_t lastReads, lastDiskReads;
    static uint64_t lastBytes, lastDiskBytes, lastFsMicros, lastGeoMicros;
    uint32_t reads, diskReads;
    uint64_t bytes, diskBytes, fsMicros, geoMicros = NitroPort_Gx3dProducerWaitMicros();
    static u64 lastLogTicks;
    u64 logTicks = __atomic_load_n(&sLogWriteTicks, __ATOMIC_RELAXED);

    NitroPort_FsReadStats(&reads, &bytes, &fsMicros);
    NitroPort_PakDiskStats(&diskReads, &diskBytes);
    if (sFrameExit != 0 && TicksMs(enter - sFrameExit) > STALL_GAME_MS) {
        NitroPort_Log("[stall] frame %lu: %.0f ms in the game (file reads: %lu, %llu KB, %.0f ms, of them from the SD card %lu, %llu KB; "
                      "waiting for the geometry thread: %.0f ms; the log written meanwhile: %.0f ms)",
                      sFrame, TicksMs(enter - sFrameExit), (unsigned long)(reads - lastReads),
                      (unsigned long long)((bytes - lastBytes) / 1024u),
                      (double)(fsMicros - lastFsMicros) / 1000.0, (unsigned long)(diskReads - lastDiskReads),
                      (unsigned long long)((diskBytes - lastDiskBytes) / 1024u), (double)(geoMicros - lastGeoMicros) / 1000.0,
                      TicksMs(logTicks - lastLogTicks));
    }
    lastLogTicks = logTicks;
    lastReads = reads;
    lastBytes = bytes;
    lastDiskReads = diskReads;
    lastDiskBytes = diskBytes;
    lastFsMicros = fsMicros;
    lastGeoMicros = geoMicros;
}

/* A halt shown faster than 1x, its V-blank come: whether a frame was late
 * since the halt before, and the longest a frame took from its V-blank to
 * composed since then (none composed: 0), for the screens' rate
 * (NitroPort_SpeedNote). A step of the rate goes in the log (the first
 * 64). */
static void NoteSpeed(void)
{
    static u32 lastLate;
    static unsigned lines;
    u32 late = __atomic_load_n(&sComposeLate, __ATOMIC_RELAXED);
    u32 span = __atomic_exchange_n(&sComposeSpan, 0u, __ATOMIC_RELAXED);
    int every = NitroPort_SpeedComposeEvery();

    NitroPort_SpeedNote(late != lastLate, (unsigned)((u64)span * 1000000u / SYSCLOCK_ARM11));
    lastLate = late;
    if (NitroPort_SpeedComposeEvery() != every && lines < 64) {
        lines++;
        NitroPort_Log("[speed] frame %lu: the screens composed every %d V-blanks now (%d before), at %.1fx",
                      sFrame, NitroPort_SpeedComposeEvery(), every, SpeedHalves() / 2.0);
    }
}

void NitroPort_OnFrame(void)
{
    u32 held;
    u64 enter = svcGetSystemTick(), vblankWait = 0, readWait = 0;

    NoteGameStall(enter);

    NitroPort_SoundPumpReplies(); /* never raise ARM9 FIFO IRQ from DSP thread */
    /* The remaster's wider view only while the 3D is on the upper screen
     * (the intro has it on the lower one): from the next command on. */
    if (sRemaster && sCompose.wide) {
        if (NitroPort_EngineAOnTop() && NitroPort_PixelField()) {
            /* (the field at the DS's pixel size: the whole 400 x 240) */
            NitroPort_Gx3dSetView(NITRO_PIXEL_FIELD_W, NITRO_PIXEL_FIELD_H);
        } else if (!NitroPort_EngineAOnTop() && NitroPort_PixelFieldLower()) {
            /* (the Underground at the DS's pixel size: the lower screen's
             * whole 320 x 240) */
            NitroPort_Gx3dSetView(NITRO_PIXEL_LOWER_W, NITRO_PIXEL_FIELD_H);
        } else {
            NitroPort_Gx3dSetWideView(NitroPort_EngineAOnTop() ? 320 : 256);
        }
    }
    /* 60 frames a second (the in-between scenes) in the game itself, not
     * on the screens made of pictures (the opening, the title, the start
     * of the game, the credits, the cutscenes: NitroPort_WidePictures):
     * those stay at the game's 30, as made (their 2D animations flickered
     * black and jittered between the in-between frames, 2026-10-21). From
     * the next scene on. */
    /* (and not above 1x SPEED: the game makes more scenes itself then, the
     * in-between ones would only add work) */
    if (sRemaster) {
        NitroPort_Gx3dSetInterpolation(sFps60 && !NitroPort_WidePictures() && !NitroPort_Field30() && SpeedHalves() <= 2);
    }
    NitroPort_Gx3dFlush();        /* the geometry thread has the frame's commands */
    sFrame++;
    if (!sWatchdogHasHome && !aptMainLoop()) {
        Quit();   /* closed from the HOME menu */
    }

    hidScanInput();
    held = hidKeysHeld();
    /* Every button is the game's: no button combinations of the port's
     * while playing (since 2026-10-23; they were L + R with SELECT:
     * the log on screen, B: the look, X: a wide art capture, A: the wide
     * art taken in again, Y: the 3D image saved, and while L and R were
     * held those buttons didn't reach the game, its soft reset L + R +
     * START + SELECT included). The log is still written to log.txt, and
     * comes up on screen by itself when something goes wrong. (The art
     * folder's pictures aren't shared here, without the game's art for the
     * repository's wideart/: the PC runner does that, from the pictures or
     * captures, docs/WIDE_ART.md. Looking for their screens a few times a
     * second, and the sharing itself, cost frames, 2026-10-20.) */
    Platinum_SetButtons(DsButtons(held));
    if (sRemaster && (NitroPort_LowerMenuOn() || NitroPort_LowerMenuKeptShown()) && NitroPort_ComposeLowerMenuShown()) {
        /* The lower screen as the menu (nitro_port_lowermenu.h), as it's
         * shown (not while the compositor shows the DS's screen instead):
         * a touch that begins in its panel is the game's, at the DS's
         * pixel there; one on the frame presses its buttons. */
        touchPosition touch;
        int x = 0, y = 0;

        if (held & KEY_TOUCH) {
            hidTouchRead(&touch);
            if (NitroPort_LowerMenuTouch(1, touch.px, touch.py, &x, &y)) {
                Platinum_SetTouch(1, x, y);
            } else {
                Platinum_SetTouch(0, 0, 0);
            }
        } else {
            NitroPort_LowerMenuTouch(0, 0, 0, NULL, NULL);
            Platinum_SetTouch(0, 0, 0);
        }
    } else if (held & KEY_TOUCH) {
        touchPosition touch;

        hidTouchRead(&touch);
        if (sRemaster) {
            /* The DS's 256x192 screen fills the 320x240 one. */
            Platinum_SetTouch(1, touch.px * 4 / 5, touch.py * 4 / 5);
        } else {
            /* The DS's 256x192 screen sits in the middle of the 320x240 one. */
            Platinum_SetTouch(1, touch.px - 32, touch.py - 24);
        }
    } else {
        Platinum_SetTouch(0, 0, 0);
    }

    if (sFrame % 60 == 0) {
        Status("Running: frame %lu", sFrame);
    }

    if (sScreensDirty) {
        WaitForDrawing();
        sScreensDirty = false;
        if (sShowLog) {
            DrawLogScreens();
        } else {
            /* (the consoles turned double buffering off) */
            gfxSetScreenFormat(GFX_TOP, GSP_RGB565_OES);
            gfxSetScreenFormat(GFX_BOTTOM, GSP_RGB565_OES);
            gfxSetDoubleBuffering(GFX_TOP, true);
            gfxSetDoubleBuffering(GFX_BOTTOM, true);
            ClearScreens();
            sMustDraw[0] = sMustDraw[1] = true;
            __atomic_store_n(&sComposeForce, true, __ATOMIC_RELEASE);
        }
    }

    sFrameShown = SpeedFrameShown();
    /* (wanted again where the game halts on in a loop of its own) */
    LeaveOutUnwantedScene();
    if (sFrameShown) {
        sDrawPending = true;
    }
    if (sFrameShown && SpeedHalves() > 2) {
        /* Faster than 1x the game hardly waits, and the threads below it
         * on its core (the display thread, a New 3DS's lower screen's
         * drawer, an Old 3DS's drawers) only run while it does: they were
         * left with the last frame half done (the lower screen not drawn
         * again, the screens black after a battle). Each frame shown waits
         * till they're done with the one before (two frames at most), and
         * for the V-blank below. */
        u64 start = svcGetSystemTick();

        while ((DrawersBusy() || __atomic_load_n(&sComposing, __ATOMIC_ACQUIRE)) &&
               svcGetSystemTick() - start < 2 * FRAME_TICKS) {
            svcSleepThread(500000LL);
        }
    }
    if (sFrameShown) {
        u64 now = svcGetSystemTick();
        bool ahead = sDeadline == 0 || now < sDeadline || SpeedHalves() > 2;
        /* Half a frame or more to go until the V-blank. */
        bool early = sDeadline == 0 || (ahead && sDeadline - now >= FRAME_TICKS / 2);

        if (sShowLog) {
            if (!DrawersBusy()) {
                gfxFlushBuffers();
                gfxSwapBuffers();
            }
        } else if (sHaltsSinceVBlankWork >= 2) {
            /* The game doesn't say when its V-blank work is done (a loop
             * of its own): drawn here, before the V-blank. */
            if (DrawFrame(false)) {
                sDrawPending = false;
            }
        } else if (early) {
            /* Drawn after the V-blank work (NitroPort_VBlankWorkDone); and
             * a 3D image that came out since is shown a frame sooner when
             * there's time for it before the V-blank. With little time
             * left (or none, behind) the drawer would make the game wait
             * for it below, and the next V-blank work draws soon anyway. */
            DrawFrame(true);
        }
        if (sHaltsSinceVBlankWork < 2) {
            sHaltsSinceVBlankWork++;
        }

        /* Wait for the V-blank only when ahead: a frame that took too long
         * isn't made to wait for another one as well. When far behind, stop
         * trying to catch up. */
        if (ahead) {
            u64 waitStart = svcGetSystemTick();

            gspWaitForVBlank();
            sDeadline = svcGetSystemTick() + FRAME_TICKS;
            vblankWait = sDeadline - FRAME_TICKS - waitStart;
            if (SpeedHalves() > 2) {
                NoteSpeed();
            }
        } else if (now - sDeadline > 3 * FRAME_TICKS) {
            sDeadline = now + FRAME_TICKS;
        } else {
            sDeadline += FRAME_TICKS;
        }
    }

    /* The game changes the display as soon as this returns (its V-blank
     * work): a drawer still reading it would show some of that. Let it
     * finish (usually it has). Faster than 1x a drawer on core 0 as well:
     * at 1x it reads while the game waits for the V-blank; faster, the
     * game hardly waits, and it went on reading through the frames that
     * aren't shown, their changes in it (a battle's lower screen garbled at
     * 4x, 2026-10-25). (Only after a frame shown is there one reading.) */
    {
        u64 start = svcGetSystemTick();

        if (SpeedHalves() > 2) {
            while (DrawersStillReading() && svcGetSystemTick() - start < 2 * FRAME_TICKS) {
                svcSleepThread(100000LL);
            }
        } else {
            WaitForReading(FRAME_TICKS);
        }
        readWait = svcGetSystemTick() - start;
        sPerfReadWaitTicks += readWait;
    }
    PerfFrame(enter);
    sFrameExit = svcGetSystemTick();
    if (TicksMs(sFrameExit - enter) > STALL_PORT_MS) {
        NitroPort_Log("[stall] frame %lu: %.0f ms in the port between frames (V-blank wait %.0f, drawers "
                      "reading %.0f)", sFrame, TicksMs(sFrameExit - enter), TicksMs(vblankWait), TicksMs(readWait));
        sFrameExit = svcGetSystemTick();
    }
}

/* ------------------------------------------------------------- starting */

/* The console's profile stands in for the DS's user settings. */
static void ReadProfile(PlatinumSettings *settings)
{
    u8 language;
    u16 name[0x1C / 2];
    u8 birthday[2];
    int i;

    Platinum_DefaultSettings(settings);
    if (R_FAILED(cfguInit())) {
        return;
    }
    /* The DS's language codes are the 3DS's first six. */
    if (R_SUCCEEDED(CFGU_GetSystemLanguage(&language)) && language <= 5) {
        settings->language = language;
    }
    memset(name, 0, sizeof(name));
    if (R_SUCCEEDED(CFGU_GetConfigInfoBlk2(sizeof(name), 0x000A0000, name)) && name[0] != 0) {
        for (i = 0; i < 10 && name[i] != 0; i++) {
            settings->nickname[i] = name[i];
        }
        settings->nickname[i] = 0;
    }
    if (R_SUCCEEDED(CFGU_GetConfigInfoBlk2(sizeof(birthday), 0x000A0001, birthday)) &&
        birthday[0] >= 1 && birthday[0] <= 12 && birthday[1] >= 1 && birthday[1] <= 31) {
        settings->birthMonth = birthday[0];
        settings->birthDay = birthday[1];
    }
    cfguExit();
}

static void GameThread(void *arg)
{
    (void)arg;
    CatchCrashes();
    Platinum_Run(&sSettings);
}

/* Wait for a request to quit, watching that frames keep coming. */
static void Watch(void)
{
    unsigned long lastFrame = sFrame;
    int quietTicks = 0;

    int composingTicks = 0;
    u32 lastComposeAttempt = 0;

    while (!LightEvent_TryWait(&sQuit)) {
        svcSleepThread(250 * 1000000LL);
        /* The display thread inside one frame for 2 seconds: stuck (the
         * GPU hung on a draw, most likely); where, once, for the log. */
        if (sRemaster && __atomic_load_n(&sComposing, __ATOMIC_SEQ_CST) &&
            !__atomic_load_n(&sSuspended, __ATOMIC_SEQ_CST)) {
            u32 attempt = __atomic_load_n(&sComposeAttempt, __ATOMIC_RELAXED);
            /* A busy display may finish and enter a different frame
             * between every poll. Only time the SAME attempt. */
            if (attempt != lastComposeAttempt) {
                lastComposeAttempt = attempt;
                composingTicks = 0;
            }
            if (++composingTicks == 8) {
                unsigned first, count, draws;
                const char *stage = NitroPort_PicaStageNow(&first, &count, &draws);
                NitroPort_Log("[gx3d] the display thread has been in one frame for 2 seconds: stuck in %s "
                              "(the last draw: %u vertices from %u; %u draws so far)", stage, count, first, draws);
            }
        } else {
            composingTicks = 0;
        }
        if (sFrame != lastFrame || (!sWatchdogHasHome && !aptIsActive())) {
            /* Frames are coming, or the HOME menu is up (no frames then). */
            if (sWatchdogHasHome && sFrame != lastFrame) {
                /* Frames again after all (a slow start, a long load): back
                 * to the game, which looks after HOME again. */
                sWatchdogHasHome = false;
                NitroPort_Log("Frames are coming again (frame %lu): back to the game.", sFrame);
                Status("Running");
                ShowLog(false);
            }
            lastFrame = sFrame;
            quietTicks = 0;
            continue;
        }
        /* The first frame can take a while (the game loads what it starts
         * with from the SD card): a minute then, 5 seconds afterwards. */
        if (++quietTicks == (lastFrame == 0 ? 240 : 20) && !sWatchdogHasHome) {
            sWatchdogHasHome = true;
            WaitForDrawing();
            ShowLog(true);
            if (sScreensDirty) {
                sScreensDirty = false;
                DrawLogScreens();
            }
            NitroPort_Log("The game hasn't shown a frame for %d seconds (stuck at frame %lu). "
                          "It's probably waiting for a part of the port that isn't done yet: "
                          "see the lines above. Close it from the HOME menu.", lastFrame == 0 ? 60 : 5, lastFrame);
            Status("Stuck at frame %lu (see the log)", lastFrame);
        }
        if (sWatchdogHasHome && !aptMainLoop()) {
            break;
        }
    }
}

int main(int argc, char **argv)
{
    const char *error;
    s32 priority = 0x30;

    NoteForwarder(argc, argv);
    LightLock_Init(&sLogLock);
    EnableSpeedup();            /* New 3DS: 804 MHz and the L2 cache */
    gfxInitDefault();
    gfxSetScreenFormat(GFX_TOP, GSP_RGB565_OES);
    gfxSetScreenFormat(GFX_BOTTOM, GSP_RGB565_OES);
    ClearScreens();
    MakeColorTable();
    LightEvent_Init(&sQuit, RESET_ONESHOT);
    CatchCrashes();
    /* No log on the screens at the start (ShowLogNow when something goes
     * wrong): they stay black until the game's first frame, which sets
     * them up for the game (sScreensDirty). */
    sScreensDirty = true;

    mkdir("sdmc:/3ds", 0777);
    mkdir(DATA_DIR, 0777);
    remove(LOG_PREV_PATH);
    rename(LOG_PATH, LOG_PREV_PATH);
    sLog = fopen(LOG_PATH, "w");
    StartLogThread();

    error = Platinum_OpenPak(PAK_PATH, MANIFEST_PATH);
    if (error != NULL) {
        ShowLogNow();
        NitroPort_Log("Can't start: %s.", error);
        NitroPort_Log("Put platinum3ds.pak and manifest.json (made with the builder "
                      "from your own cartridge) in " DATA_DIR "/.");
        WaitForStart();
    } else {
        ReadProfile(&sSettings);
        sSettings.savePath = SAVE_PATH;
        svcGetThreadPriority(&priority, CUR_THREAD_HANDLE);
        {
            bool isNew3ds = false;

            APT_CheckNew3DS(&isNew3ds);
            {
                /* More of the data pack kept in memory on a New 3DS (its
                 * larger memory), and the field's small files read into
                 * it now: going between a route and a town reads 120-240
                 * small pieces in a frame (2026-10-30). */
                u64 warmStart;
                uint32_t kb;

                LogSdReadTimes();
                warmStart = svcGetSystemTick();
                if (isNew3ds) {
                    NitroPort_PakCacheBlocks(2048);
                }
                kb = NitroPort_PakWarmField();
                NitroPort_Log("[perf] data pack: %u MB kept in memory at most; the field's small files read ahead (%lu KB, %.0f ms)",
                              isNew3ds ? 16u : 4u, (unsigned long)kb, TicksMs(svcGetSystemTick() - warmStart));
            }
            ReadRemasterConfig(isNew3ds);
            ReadOptions();
            StartGpu(priority, isNew3ds);
            NitroPort_Gx3dSetWideView(sRemaster && sCompose.wide ? 320 : 256);
            NitroPort_SetWideScreen(sRemaster && sCompose.wide ? 32 : 0);
            if (sRemaster && sCompose.wide && NitroPort_WideArtLoad(WIDE_ART_DIR) > 0) {
                /* read ahead, before the game starts (not while a screen
                 * waits for its picture) */
                u64 start = svcGetSystemTick();
                int read = NitroPort_WideArtPreload(1 << 30);

                NitroPort_Log("[wide art] %d read ahead in %.0f ms", read,
                              (double)(svcGetSystemTick() - start) * 1000.0 / SYSCLOCK_ARM11);
            }
            StartGeometry(priority, isNew3ds);   /* first: core 1's share */
            CheckCoreSpeed(priority, isNew3ds);  /* (with that share, nothing drawing yet) */
            StartDrawers(priority, isNew3ds);
            StartMapDrawer(priority, isNew3ds);
            if (sDrawerCount == 2) {
                NitroPort_Log("[perf] %s 3DS; drawing: the 3D engine's screen on core %d, the other on core %d",
                              isNew3ds ? "New" : "Old", sDrawers[0].core, sDrawers[1].core);
            } else {
                NitroPort_Log("[perf] %s 3DS; drawing: %s", isNew3ds ? "New" : "Old",
                              sDrawerCount == 1 ? "both screens on core 0" : "no thread!");
            }
        }
        StartSound(priority);
        aptHook(&sAptHook, OnAptEvent, NULL);   /* (after citro3d's: called before it) */
        if (CreateThreadPatiently(GameThread, NULL, GAME_STACK_SIZE, priority, -2, true) == NULL) {
            ShowLogNow();
            NitroPort_Log("Can't start the game's thread.");
            LogThreadTrouble("the game", GAME_STACK_SIZE, priority, -2);
            WaitForStart();
        } else {
            Status("Running");
            /* A step above the game's threads, so the watch below runs even
             * if the game never stops to wait. */
            svcSetThreadPriority(CUR_THREAD_HANDLE, priority - 1);
            Watch();
        }
    }

    /* Closing: each step logged (a close that hangs shows where). */
    StopLogThread();   /* (from here, each line into the file at once) */
    __atomic_store_n(&sQuitting, true, __ATOMIC_SEQ_CST);
    __atomic_store_n(&sSuspended, true, __ATOMIC_SEQ_CST);
    {
        u64 start = svcGetSystemTick();

#define QUIT_STEP(what, call) do { u64 t0 = svcGetSystemTick(); call; \
            NitroPort_Log("[quit] %s (%.0f ms)", what, (double)(svcGetSystemTick() - t0) * 1000.0 / SYSCLOCK_ARM11); } while (0)
        NitroPort_Log("[quit] closing");
        QUIT_STEP("drawing threads stopped", StopDrawers());
        QUIT_STEP("the map's drawer stopped", StopMapDrawer());
        QUIT_STEP("geometry stopped", StopGeometry());
        QUIT_STEP("display stopped", StopGpu());
        QUIT_STEP("sound stopped", StopSound());
        QUIT_STEP("the save's file written", NitroPort_CardFlush());
        aptUnhook(&sAptHook);
#undef QUIT_STEP
        NitroPort_Log("[quit] done in %.0f ms%s%s", (double)(svcGetSystemTick() - start) * 1000.0 / SYSCLOCK_ARM11,
                      sStopFailed ? "; a thread didn't stop: ending the program at once" : "",
                      sStopFailed && sRestarting ? " (not started again)" : sRestarting ? "; starting again" : "");
    }
    if (sLog != NULL) {
        LogWritePending();
        fclose(sLog);
        sLog = NULL;
    }
    if (sStopFailed) {
        /* Tearing the program down (libctru's services, the heap) around a
         * thread still running crashed it on the way out; the kernel ends
         * every thread at once instead. */
        svcExitProcess();
    }
    gfxExit();
    return 0;
}
