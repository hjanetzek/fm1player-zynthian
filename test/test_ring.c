/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Ronald Summers and contributors */
/* The ring against the host's period: the mock core plays a steady tone ($FM1_MOCK_TONE, never 0), run() is called in real
 * time with periods of 256, 1024 and 2048 frames (the quantum changing at runtime, no buf-size options: the plugin learns
 * the period from run()), then a second instance that gets nominalBlockLength 1024 at instantiate. For each period, after
 * a short settling time: no underrun (debug 2), no gap in the audio (3 or more zero samples in a row), the ring's target
 * (debug 9) = 768 + the period's excess over the Duet's 256 frames at 48 kHz (236 device frames), FP_LAT (debug 10) =
 * the target + 391.
 *   ./test_ring ../fm1player.so [rate] [low] [core=PATH]
 *     exit 1 on a failure; low: Latency = Low (no ring: the same checks but the target's, plus no late period, debug 6);
 *     core=PATH: a real core instead of the mock (silent: no tone check; for Low's budget at a large period) */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>
#include <time.h>
#include <unistd.h>
#include <dlfcn.h>
#include <lv2/core/lv2.h>
#include <lv2/atom/atom.h>
#include <lv2/atom/forge.h>
#include <lv2/urid/urid.h>
#include <lv2/options/options.h>
#include <lv2/buf-size/buf-size.h>

#define NPORT 69
#define P_LATENCY 68
#define MAXP 2048
#define RING_DEF 768                                         /* the plugin's default ring (frames at 44.1 kHz) */
#define DUET_P 236                                           /* 256 frames at 48 kHz in device frames (235.2, rounded up) */
#define LAT_EXTRA (2 * 128 + 3 * 45)                         /* FP_LAT - the target */

static char *uris[128];
static LV2_URID map_cb(LV2_URID_Map_Handle h, const char *u)
{
    int i;
    (void)h;
    for (i = 0; i < 128 && uris[i]; i++)
        if (!strcmp(uris[i], u))
            return (LV2_URID)(i + 1);
    uris[i] = strdup(u);
    return (LV2_URID)(i + 1);
}
static int fails;
#define CHECK(c, ...) do { if (c) printf("  ok   "); else { printf("  FAIL "); fails++; } printf(__VA_ARGS__); printf("\n"); } while (0)

static const LV2_Descriptor *d;
static int (*fpdbg)(int);
static LV2_Handle h;
static double rate = 48000.0, t_wall;
static int low;
static const char *core;
static int base = RING_DEF;                                  /* the core's ring at the Duet's period (the mock: the default) */
static float ctl[NPORT], L[MAXP], R[MAXP];
static struct { LV2_Atom_Sequence s; uint8_t buf[1024]; } seq;
static LV2_Atom_Forge forge;
static long zrun, gaps, heard;                               /* zero samples in a row, runs of >= 3, nonzero samples */

static void period(uint32_t n, int measure)
{
    struct timespec now, tgt;
    LV2_Atom_Forge_Frame fr;
    uint32_t i;
    double w;
    lv2_atom_forge_set_buffer(&forge, (uint8_t *)&seq, sizeof seq);
    lv2_atom_forge_sequence_head(&forge, &fr, 0);
    lv2_atom_forge_pop(&forge, &fr);
    d->run(h, n);
    for (i = 0; measure && i < n; i++) {
        if (L[i] != 0.0f || R[i] != 0.0f) {
            heard++;
            zrun = 0;
        } else if (++zrun == 3) {
            gaps++;
        }
    }
    t_wall += n / rate;
    clock_gettime(CLOCK_MONOTONIC, &now);
    w = t_wall - (now.tv_sec + now.tv_nsec * 1e-9);
    if (w > 0) {
        tgt.tv_sec = (time_t)w;
        tgt.tv_nsec = (long)((w - (double)tgt.tv_sec) * 1e9);
        nanosleep(&tgt, 0);
    }
}
static void seconds(uint32_t n, double s, int measure)
{
    long k = (long)(s * rate / n + 0.5);
    while (k-- > 0)
        period(n, measure);
}
static void start_clock(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    t_wall = now.tv_sec + now.tv_nsec * 1e-9;
}

static int instance(const LV2_Feature *const *feats)
{
    int i;
    h = d->instantiate(d, rate, "/tmp/kb", feats);
    if (!h) { puts("FAIL instantiate"); return 0; }
    d->connect_port(h, 0, &seq);
    d->connect_port(h, 1, L);
    d->connect_port(h, 2, R);
    for (i = 3; i < NPORT; i++) {
        ctl[i] = i == 3 ? 0.7f : ((i >= 5 && i < 11) || i == 25) ? 64.f : 0.f;
        d->connect_port(h, (uint32_t)i, &ctl[i]);
    }
    ctl[P_LATENCY] = low ? 1.0f : 0.0f;
    d->activate(h);
    start_clock();
    for (i = 0; i < 300 && !fpdbg(0); i++)                   /* booted (the worker loads the core once the controls ran) */
        period(256, 0);
    return fpdbg(0);
}

/* settle, then measure one period size; the target is to follow a period of `largest` frames */
static void check_period(uint32_t n, uint32_t largest, double settle, const char *what)
{
    int u0, l0, tgt, lat, want;
    uint32_t p = (uint32_t)ceil(n * 44100.0 / rate);         /* the period in device frames */
    seconds(n, settle, 0);
    u0 = fpdbg(2);
    l0 = fpdbg(6);
    zrun = gaps = heard = 0;
    seconds(n, 3.0, 1);
    tgt = fpdbg(9);
    lat = fpdbg(10);
    p = (uint32_t)ceil(largest * 44100.0 / rate);
    want = base + (p > DUET_P ? (int)(p - DUET_P) : 0);
    p = (uint32_t)ceil(n * 44100.0 / rate);
    printf("%s: %u frames at %.0f Hz (%u device frames, %.1f ms): target %d, FP_LAT %d (%.1f ms), underruns %d, gaps %ld\n",
           what, n, rate, p, n * 1000.0 / rate, tgt, lat, lat * 1000.0 / 44100.0, fpdbg(2) - u0, gaps);
    CHECK(fpdbg(2) - u0 == 0, "no underrun in 3 s (%d)", fpdbg(2) - u0);
    if (!core)
        CHECK(gaps == 0 && heard > 0, "the tone is continuous (%ld gaps, %ld samples heard)", gaps, heard);
    if (low) {
        CHECK(fpdbg(6) - l0 == 0, "Low: no period ran late (%d)", fpdbg(6) - l0);
        CHECK(fpdbg(7) == 1, "Low: run() has the core");
    } else {
        CHECK(tgt >= want && tgt <= want + 2, "the ring's target follows the period: %d (want %d)", tgt, want);
        CHECK(lat == tgt + LAT_EXTRA, "FP_LAT follows the target: %d (want %d)", lat, tgt + LAT_EXTRA);
    }
}

int main(int argc, char **argv)
{
    void *dl;
    const LV2_Descriptor *(*get)(uint32_t);
    LV2_URID_Map map = {0, map_cb};
    LV2_Feature fmap = {LV2_URID__map, &map};
    const LV2_Feature *feats[] = {&fmap, 0, 0};
    int32_t nominal = 1024, maxb = 4096;
    LV2_Options_Option opts[3];
    LV2_Feature fopts = {LV2_OPTIONS__options, opts};
    int i;
    if (argc > 2) rate = atof(argv[2]);
    for (i = 3; i < argc; i++)
        if (!strcmp(argv[i], "low")) low = 1;
        else if (!strncmp(argv[i], "core=", 5)) core = argv[i] + 5;
    dl = dlopen(argc > 1 ? argv[1] : "../fm1player.so", RTLD_NOW);
    if (!dl) { fprintf(stderr, "%s\n", dlerror()); return 2; }
    get = (const LV2_Descriptor * (*)(uint32_t))dlsym(dl, "lv2_descriptor");
    d = get(0);
    fpdbg = (int (*)(int))dlsym(dl, "fm1player_debug");
    if (!fpdbg) { puts("FAIL no debug hook"); return 1; }
    {
        char cmd[1200];
        snprintf(cmd, sizeof cmd, "rm -rf /tmp/kb && mkdir -p /tmp/kb/cores /tmp/kb/data && cp '%s' /tmp/kb/cores/%s",
                 core ? core : "./mock_core.so", core ? strrchr(core, '/') ? strrchr(core, '/') + 1 : core : "mock.fm1core");
        if (system(cmd)) return 2;
    }
    setenv("FM1_DATA", "/tmp/kb/data", 1);
    setenv("FM1_MOCK_TONE", "1", 1);
    if (access("/dev/shm", W_OK)) {
        static char shm_tmp[] = "/tmp/fm1player-shm.XXXXXX";
        if (mkdtemp(shm_tmp))
            setenv("FM1_SHM_DIR", shm_tmp, 1);
    }
    lv2_atom_forge_init(&forge, &map);
    printf("rate %.0f Hz, Latency %s, %s\n", rate, low ? "Low" : "Safe", core ? core : "the mock core's tone");

    /* 1: no options; the quantum changes at runtime 256 -> 1024 -> 2048 -> 256 */
    if (!instance(feats)) { puts("FAIL the core did not boot"); return 1; }
    if (core) {                                              /* (a real core's own: periods of 256 so far) */
        uint32_t p = (uint32_t)ceil(256 * 44100.0 / rate);
        base = fpdbg(9) - (p > DUET_P ? (int)(p - DUET_P) : 0);
        printf("the core's ring at the Duet's period: %d\n", base);
    }
    check_period(256, 256, 1.0, "no options");
    check_period(1024, 1024, 0.5, "runtime change");
    check_period(2048, 2048, 0.5, "runtime change");
    check_period(256, 2048, 0.5, "back (the ring keeps the largest period until the next power-on)");
    d->deactivate(h);
    d->cleanup(h);

    /* 2: the host gives nominalBlockLength 1024 (and maxBlockLength 4096): the target is set at instantiate */
    opts[0] = (LV2_Options_Option){LV2_OPTIONS_INSTANCE, 0, map_cb(0, LV2_BUF_SIZE__nominalBlockLength), sizeof nominal,
                                   map_cb(0, LV2_ATOM__Int), &nominal};
    opts[1] = (LV2_Options_Option){LV2_OPTIONS_INSTANCE, 0, map_cb(0, LV2_BUF_SIZE__maxBlockLength), sizeof maxb,
                                   map_cb(0, LV2_ATOM__Int), &maxb};
    opts[2] = (LV2_Options_Option){LV2_OPTIONS_INSTANCE, 0, 0, 0, 0, 0};
    feats[1] = &fopts;
    if (!instance(feats)) { puts("FAIL the core did not boot (2)"); return 1; }
    if (!low) {
        int tgt = fpdbg(9);
        uint32_t p = (uint32_t)ceil(1024 * 44100.0 / rate);
        CHECK(tgt >= base + (int)(p - DUET_P), "nominalBlockLength 1024: the target is set before a period of 1024 came "
              "(%d)", tgt);
    }
    check_period(1024, 1024, 0.3, "nominalBlockLength 1024");
    d->deactivate(h);
    d->cleanup(h);
    printf("%s\n", fails ? "FAILED" : "all ring checks passed");
    return fails ? 1 : 0;
}
