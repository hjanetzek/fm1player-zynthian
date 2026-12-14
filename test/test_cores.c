/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Ronald Summers and contributors */
/* Every core in ../cores, one after the other (chosen as a host applies a preset: LV2 state): it boots, its screen and
 * panel block are published, a MIDI note (and, if that is silent, its own channel / notes (alt_note), then a key through
 * Notes as keys; a generative firmware: that it sounds at all) makes audio. Prints per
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
/* the screen-change check: the reader word (header offset 24) says the screen is shown; the plugin converts the
 * screen at its publish rate only then, else once a second */
static uint32_t touches;
static void shm_touch(void)
{
    char p[256];
    FILE *f;
    snprintf(p, sizeof p, "%s/fm1player_%d", shm_dir(), (int)getpid());
    if ((f = fopen(p, "r+b"))) {
        touches++;
        fseek(f, 24, SEEK_SET);
        fwrite(&touches, 4, 1, f);
        fclose(f);
    }
}
static double play(double sec, double *peak);
/* seconds until the published screen differs from snap (-1: not within max_s); watched: the reader word is bumped */
static double wait_change(const uint8_t *snap, double max_s, int watched)
{
    double t0 = now_s();
    while (now_s() - t0 < max_s) {
        if (watched)
            shm_touch();
        play(0.01, 0);
        read_shm(0);
        if (memcmp(shm + 32, snap, 240 * 240 * 3))
            return now_s() - t0;
    }
    return -1.0;
}
/* an input that changes the screen (EDIT, else SELECT, else K1), then the wait; -1: no change seen */
static float *ctlp;
static double kick_and_wait(int watched, int *how)
{
    static uint8_t snap[240 * 240 * 3];
    double t;
    int step;
    for (step = 0; step < 3; step++) {
        if (watched)
            shm_touch();
        play(0.3, 0);                                             /* (a still screen to start from) */
        read_shm(0);
        memcpy(snap, shm + 32, sizeof snap);
        if (step == 0) ctlp[11 + 4] = 1;                          /* EDIT */
        else if (step == 1) ctlp[5] = (float)(((int)ctlp[5] + 3) % 128);   /* SELECT +3 */
        else ctlp[7] = (float)(((int)ctlp[7] + 5) % 128);         /* K1 +5 */
        t = wait_change(snap, 2.0, watched);
        ctlp[11 + 4] = 0;
        if (t >= 0) {
            *how = step;
            return t;
        }
    }
    return -1.0;
}
static const char *pb_str(int off, int n) { static char s[16][64]; static int k; k = (k + 1) & 15; memcpy(s[k], shm + 32 + 240 * 240 * 3 + off, n); s[k][n] = 0; return s[k]; }

/* firmwares that need more than notes 60 / 64 on channel 1 to sound (README "MIDI channels"): another note / channel
 * (X0X: channel 1 is its mixer, the 909 is on 10; LOOM-8: a fresh project's T1 (channel 1) is silent, T2 plays), or that
 * sound without any note (generative: DUB-1, AMB-1 play their piece on their own; there the check is that they sound) */
static const struct { const char *id; uint8_t st, n1, n2; int generative; } alt_note[] = {
    {"x0x", 0x99, 36, 38, 0}, {"loom", 0x91, 48, 60, 0}, {"dub", 0, 0, 0, 1}, {"amb", 0, 0, 0, 1}};
static int alt_of(const char *id)
{
    unsigned i;
    for (i = 0; i < sizeof alt_note / sizeof alt_note[0]; i++)
        if (!strcmp(alt_note[i].id, id)) return (int)i;
    return -1;
}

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
        int nz, k2, ms0, run, how = 0, a;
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
        a = alt_of(ids[k]);
        if (e1 > 2 * e0 + 1e-3) how = 1;
        else if (a >= 0 && alt_note[a].st) {                      /* its own channel / notes */
            play(0.5, 0);
            e0 = play(0.5, 0);
            midi_add(alt_note[a].st, alt_note[a].n1, 110); midi_add(alt_note[a].st, alt_note[a].n2, 110);
            e2 = play(1.0, &peak);
            midi_add(alt_note[a].st & 0xEF, alt_note[a].n1, 0); midi_add(alt_note[a].st & 0xEF, alt_note[a].n2, 0);
            play(0.3, 0);
            if (e2 > 2 * e0 + 1e-3) how = 3;
        }
        if (!how) {                                              /* the panel's keys (Notes as keys) */
            play(0.5, 0);
            ctl[4] = 1;
            play(0.2, 0);
            e0 = play(0.5, 0);
            midi_add(0x90, 60, 110);
            e2 = play(1.5, &peak);
            midi_add(0x80, 60, 0);
            play(0.3, 0);
            if (e2 > 2 * e0 + 1e-3) how = 2;
            else if (a >= 0 && alt_note[a].generative && e0 > 1.0) { how = 4; e2 = e0; }
        }
        printf("%-14s %-16s %6d %8.2f %8.2f %8.1f%%  %s %s %s %s %s %s  (device ms per real ms %.2f, %s)\n", ids[k],
               pb_str(132, 31), nz, e0, how >= 2 ? e2 : e1, 100.0 * cpu, pb_str(164, 11), pb_str(176, 11), pb_str(188, 11),
               pb_str(200, 11), pb_str(212, 11), pb_str(224, 11), ms_rate, how == 1 ? "MIDI note" : how == 2 ? "key" : how == 3 ? "its own MIDI channel / notes" :
               how == 4 ? "generative: sounds without a note" : "silent");
        CHECK(how != 0, "%s: a key press makes audio (peak %.3f)", ids[k], peak);
        if (peak > 1.0)
            printf("  note %s: peaks at %.3f with two notes at Level 0.7 (the firmware's own level)\n", ids[k], peak);
        CHECK(ms_rate > 0.9, "%s: the device clock keeps up", ids[k]);
        {   /* the screen follows a change: at once while shown, within about a second while nobody looks */
            static const char *in[3] = {"EDIT", "SELECT", "K1"};
            int hw = -1, hu = -1;
            double tw, tu;
            ctlp = ctl;
            tw = kick_and_wait(1, &hw);
            play(2.5, 0);                                         /* (nobody looks any more) */
            tu = kick_and_wait(0, &hu);
            CHECK(tw >= 0 && tw < 0.25, "%s: the screen follows a change while shown (%s: %.0f ms)", ids[k],
                  hw >= 0 ? in[hw] : "-", tw * 1000.0);
            CHECK(tu >= 0 && tu < 1.4, "%s: and within a second while nobody looks (%s: %.0f ms)", ids[k],
                  hu >= 0 ? in[hu] : "-", tu * 1000.0);
            {   /* K1 turned every 50 ms for 2 s: the screen's changes seen (nobody looking: at most one a second) */
                int w, nch[2] = {0, 0};
                static uint8_t last[240 * 240 * 3];
                for (w = 1; w >= 0; w--) {
                    double t0;
                    long it = 0;
                    if (!w)
                        play(2.5, 0);
                    read_shm(0);
                    memcpy(last, shm + 32, sizeof last);
                    t0 = now_s();
                    while (now_s() - t0 < 2.0) {
                        if (w)
                            shm_touch();
                        if (++it % 5 == 0)
                            ctl[7] = (float)(((int)ctl[7] + 1) % 128);
                        play(0.01, 0);
                        read_shm(0);
                        if (memcmp(shm + 32, last, sizeof last)) {
                            memcpy(last, shm + 32, sizeof last);
                            nch[w]++;
                        }
                    }
                }
                CHECK(nch[0] <= 3, "%s: K1 turning for 2 s: %d screen changes published while shown, %d while nobody looks",
                      ids[k], nch[1], nch[0]);
            }
        }
    }
    d->deactivate(h);
    d->cleanup(h);
    printf("%s\n", fails ? "FAILED" : "all checks passed");
    return fails ? 1 : 0;
}
