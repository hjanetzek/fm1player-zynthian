/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Ronald Summers and contributors */
/* Every core in ../cores, one after the other (chosen as a host applies a preset: LV2 state): it boots, its screen and
 * panel block are published, a MIDI note (and, if that is silent, a key through Notes as keys) makes audio. Prints per
 * core its name, button names , the CPU it costs (process CPU time per real time while it plays: the worker thread
 * runs the device clock) and how far the device clock got per real ms. A peak over 1.0 is reported, not failed.
 *   ./test_cores ../fm1player.so [id ...]        exit 1 on a failed check */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>
#include <time.h>
#include <dlfcn.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>
#include <lv2/core/lv2.h>
#include <lv2/atom/atom.h>
#include <lv2/atom/util.h>
#include <lv2/urid/urid.h>
#include <lv2/midi/midi.h>
#include <lv2/state/state.h>

#define NPORT 25
#define PERIOD 128
#define RATE 44100.0
static char *uris[64];
static LV2_URID map_cb(LV2_URID_Map_Handle h, const char *u)
{
    int i;
    (void)h;
    for (i = 0; i < 64 && uris[i]; i++)
        if (!strcmp(uris[i], u))
            return (LV2_URID)(i + 1);
    uris[i] = strdup(u);
    return (LV2_URID)(i + 1);
}
static double now_s(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
static double cpu_s(void) { struct timespec t; clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
static int fails;
#define CHECK(c, ...) do { if (c) printf("  ok   "); else { printf("  FAIL "); fails++; } printf(__VA_ARGS__); printf("\n"); } while (0)

static struct { LV2_Atom_Sequence seq; uint8_t buf[2048]; } midi;
static LV2_URID seq_t, midi_t;
static void midi_clear(void)
{
    midi.seq.atom.type = seq_t;
    midi.seq.atom.size = sizeof(LV2_Atom_Sequence_Body);
    midi.seq.body.unit = 0;
    midi.seq.body.pad = 0;
}
static void midi_add(uint8_t a, uint8_t b, uint8_t c)
{
    struct { LV2_Atom_Event ev; uint8_t m[3]; } e;
    e.ev.time.frames = 0;
    e.ev.body.size = 3;
    e.ev.body.type = midi_t;
    e.m[0] = a; e.m[1] = b; e.m[2] = c;
    lv2_atom_sequence_append_event(&midi.seq, sizeof midi, &e.ev);
}

static const char *st_id;
static int st_zero;
static const void *st_get(LV2_State_Handle sh, uint32_t key, size_t *size, uint32_t *type, uint32_t *flags)
{
    (void)sh; (void)flags;
    if (key == map_cb(0, "urn:fm1player:lv2#firmware_id")) {
        *size = strlen(st_id) + 1;
        *type = map_cb(0, LV2_ATOM__String);
        return st_id;
    }
    *size = 4;
    *type = map_cb(0, LV2_ATOM__Int);
    return &st_zero;
}

static const char *shm_dir(void) { const char *d = getenv("FM1_SHM_DIR"); return d && *d ? d : "/dev/shm"; }
static char shm_tmp[] = "/tmp/fm1player-shm.XXXXXX";
static void shm_dir_cleanup(void)
{
    char f[256];
    snprintf(f, sizeof f, "%s/fm1player_%d", shm_tmp, (int)getpid());
    unlink(f);
    rmdir(shm_tmp);
}
static void shm_dir_setup(void)
{
    if (access(shm_dir(), W_OK) == 0) return;
    if (mkdtemp(shm_tmp)) {
        setenv("FM1_SHM_DIR", shm_tmp, 1);
        atexit(shm_dir_cleanup);
        printf("  note /dev/shm isn't writable: the screen goes to %s\n", shm_tmp);
    }
}

#define SHM_SIZE (32 + 240 * 240 * 3 + 512)
static uint8_t shm[SHM_SIZE];
/* reads the shm file; returns the nonzero screen bytes (-1: none) */
static int read_shm(const char *ppm)
{
    char p[256];
    FILE *f;
    int nz = 0, i;
    snprintf(p, sizeof p, "%s/fm1player_%d", shm_dir(), (int)getpid());
    memset(shm, 0, sizeof shm);
    if (!(f = fopen(p, "rb"))) return -1;
    fread(shm, 1, sizeof shm, f);
    fclose(f);
    for (i = 0; i < 240 * 240 * 3; i++) nz += shm[32 + i] != 0;
    if (ppm && (f = fopen(ppm, "wb"))) {
        fprintf(f, "P6 240 240 255\n");
        fwrite(shm + 32, 1, 240 * 240 * 3, f);
        fclose(f);
        snprintf(p, sizeof p, "%.*s.shm", (int)strlen(ppm) - 4, ppm);   /* the whole file too (a widget can be shown it) */
        if ((f = fopen(p, "wb"))) { fwrite(shm, 1, sizeof shm, f); fclose(f); }
    }
    return nz;
}
static const char *pb_str(int off, int n) { static char s[16][64]; static int k; k = (k + 1) & 15; memcpy(s[k], shm + 32 + 240 * 240 * 3 + off, n); s[k][n] = 0; return s[k]; }

static const LV2_Descriptor *d;
static LV2_Handle h;
static float ctl[NPORT], L[PERIOD], R[PERIOD];
static int (*fpdbg)(int);
/* runs the plugin in real time for sec seconds; returns the audio energy; MIDI is sent in the first period */
static double play(double sec, double *peak)
{
    long n = 0, total = (long)(sec * RATE);
    double t = now_s(), e = 0;
    int i;
    while (n < total) {
        d->run(h, PERIOD);
        midi_clear();
        for (i = 0; i < PERIOD; i++, n++) {
            e += (double)L[i] * L[i] + (double)R[i] * R[i];
            if (peak && fabs(L[i]) > *peak) *peak = fabs(L[i]);
        }
        t += PERIOD / RATE;
        { double w = t - now_s(); if (w > 0) usleep((useconds_t)(w * 1e6)); }
    }
    return e;
}

int main(int argc, char **argv)
{
    const char *so = argc > 1 ? argv[1] : "../fm1player.so";
    void *dl;
    const LV2_Descriptor *(*get)(uint32_t);
    LV2_URID_Map map = {0, map_cb};
    LV2_Feature fmap = {LV2_URID__map, &map};
    const LV2_Feature *feats[] = {&fmap, 0};
    const LV2_State_Interface *si;
    char ids[64][64];
    int nid = 0, i, k;
    struct dirent *de;
    DIR *dir;
    shm_dir_setup();
    if (!(dl = dlopen(so, RTLD_NOW | RTLD_LOCAL))) { fprintf(stderr, "%s\n", dlerror()); return 2; }
    get = (const LV2_Descriptor * (*)(uint32_t))dlsym(dl, "lv2_descriptor");
    fpdbg = (int (*)(int))dlsym(dl, "fm1player_debug");
    d = get(0);
    seq_t = map_cb(0, LV2_ATOM__Sequence);
    midi_t = map_cb(0, LV2_MIDI__MidiEvent);
    if (argc > 2)
        for (i = 2; i < argc && nid < 64; i++) snprintf(ids[nid++], 64, "%s", argv[i]);
    else if ((dir = opendir("../cores"))) {
        while ((de = readdir(dir)) && nid < 64) {
            size_t l = strlen(de->d_name);
            if (l > 8 && !strcmp(de->d_name + l - 8, ".fm1core")) { snprintf(ids[nid], 64, "%.*s", (int)(l - 8), de->d_name); nid++; }
        }
        closedir(dir);
    }
    mkdir("out", 0755);
    system("rm -rf out/cores-data");
    setenv("FM1_DATA", "out/cores-data", 1);
    h = d->instantiate(d, RATE, "..", feats);
    CHECK(h != 0, "instantiate");
    if (!h) return 1;
    si = (const LV2_State_Interface *)d->extension_data(LV2_STATE__interface);
    d->connect_port(h, 0, &midi);
    d->connect_port(h, 1, L);
    d->connect_port(h, 2, R);
    for (i = 3; i < NPORT; i++) { ctl[i] = (i == 3) ? 0.7f : (i >= 5 && i < 11) ? 64.f : 0.f; d->connect_port(h, i, &ctl[i]); }
    midi_clear();
    d->activate(h);
    printf("%-14s %-16s %6s %8s %8s %9s  %s\n", "core", "name", "boot", "quiet", "note", "cpu", "buttons");
    for (k = 0; k < nid; k++) {
        double e0, e1, e2 = 0, peak = 0, c0, w0, cpu, ms_rate;
        int nz, k2, ms0, run, how = 0;
        char ppm[128];
        st_id = ids[k];
        ctl[4] = 0;                                               /* Notes as keys off */
        si->restore(h, st_get, 0, 0, 0);
        play(4.5, 0);                                             /* the switch and the boot (boot_ms up to 3.5 s) */
        run = fpdbg(3);
        snprintf(ppm, sizeof ppm, "out/core_%.60s.ppm", ids[k]);
        nz = read_shm(0);
        CHECK(run >= 0 && !strcmp(pb_str(100, 31), ids[k]), "%s: loaded (index %d, the panel block says '%s')", ids[k], run, pb_str(100, 31));
        CHECK(!(shm[32 + 240 * 240 * 3 + 54] & 2), "%s: not halted", ids[k]);
        e0 = play(1.0, 0);                                        /* without a note */
        c0 = cpu_s(); w0 = now_s(); ms0 = fpdbg(1);
        midi_add(0x90, 60, 110); midi_add(0x90, 64, 110);
        e1 = play(0.75, &peak);
        k2 = read_shm(ppm);                                       /* out/core_<id>.ppm, .shm: the notes held */
        if (k2 > nz) nz = k2;
        if (nz <= 2000) {                                         /* (ChoralRoot's chord view is black: EDIT shows a page) */
            ctl[11 + 4] = 1; play(0.3, 0); ctl[11 + 4] = 0; play(1.0, 0);
            k2 = read_shm(ppm);
            ctl[11 + 4] = 1; play(0.3, 0); ctl[11 + 4] = 0; play(0.5, 0);
            if (k2 > nz) nz = k2;
        }
        CHECK(nz > 2000, "%s: screen published (%d nonzero bytes)", ids[k], nz);
        e1 += play(0.75, &peak);
        midi_add(0x80, 60, 0); midi_add(0x80, 64, 0);
        cpu = (cpu_s() - c0) / (now_s() - w0);
        ms_rate = (fpdbg(1) - ms0) / ((now_s() - w0) * 1000.0);
        if (e1 > 2 * e0 + 1e-3) how = 1;
        else {                                                   /* the panel's keys (Notes as keys) */
            play(0.5, 0);
            ctl[4] = 1;
            play(0.2, 0);
            e0 = play(0.5, 0);
            midi_add(0x90, 60, 110);
            e2 = play(1.5, &peak);
            midi_add(0x80, 60, 0);
            play(0.3, 0);
            if (e2 > 2 * e0 + 1e-3) how = 2;
        }
        printf("%-14s %-16s %6d %8.2f %8.2f %8.1f%%  %s %s %s %s %s %s  (device ms per real ms %.2f, %s)\n", ids[k],
               pb_str(132, 31), nz, e0, how == 2 ? e2 : e1, 100.0 * cpu, pb_str(164, 11), pb_str(176, 11), pb_str(188, 11),
               pb_str(200, 11), pb_str(212, 11), pb_str(224, 11), ms_rate, how == 1 ? "MIDI note" : how == 2 ? "key" : "silent");
        CHECK(how != 0, "%s: a key press makes audio (peak %.3f)", ids[k], peak);
        if (peak > 1.0)
            printf("  note %s: peaks at %.3f with two notes at Level 0.7 (the firmware's own level)\n", ids[k], peak);
        CHECK(ms_rate > 0.9, "%s: the device clock keeps up", ids[k]);
    }
    d->deactivate(h);
    d->cleanup(h);
    printf("%s\n", fails ? "FAILED" : "all checks passed");
    return fails ? 1 : 0;
}
