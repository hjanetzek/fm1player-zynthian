/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Ronald Summers and contributors */
/* The Latency port switched while notes and the clock run, with the mock core (it logs which thread ticks it and any tick
 * that is not the one after the last: /tmp/kb/tick.log): Safe -> Low -> Safe -> Low -> Safe in real time. Checks: the
 * device clock never ticks a ms twice or skips one, the core changes hands at each switch (the worker, then run()'s
 * thread, ...), the plugin says who has it (debug 7), every note-on reaches the core, the clock pulses go on, nothing is
 * applied after its device ms except around a switch.
 *   ./test_latency ../fm1player.so [rate]      exit 1 on a failure */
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
#include <lv2/atom/util.h>
#include <lv2/urid/urid.h>
#include <lv2/midi/midi.h>
#include <lv2/time/time.h>

#define NPORT 69
#define P_CLOCK 67
#define P_LATENCY 68
#define PERIOD 256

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
static double rate = 48000.0, t_wall, q;
static float ctl[NPORT], L[PERIOD], R[PERIOD];
static struct { LV2_Atom_Sequence s; uint8_t buf[4096]; } seq;
static LV2_Atom_Forge forge;
static LV2_Atom_Forge_Frame seq_frame;
static LV2_URID u_midi, u_pos, u_speed, u_bar, u_barbeat, u_unit, u_bpb, u_bpm;
static long frames_total;
static int pos_sent, notes_sent;

static void period(void)
{
    struct timespec now, tgt;
    double w;
    lv2_atom_forge_set_buffer(&forge, (uint8_t *)&seq, sizeof seq);
    lv2_atom_forge_sequence_head(&forge, &seq_frame, 0);
    if (!pos_sent) {                                         /* the transport rolls at 120 BPM from 0 */
        LV2_Atom_Forge_Frame f;
        lv2_atom_forge_frame_time(&forge, 0);
        lv2_atom_forge_object(&forge, &f, 0, u_pos);
        lv2_atom_forge_key(&forge, u_speed); lv2_atom_forge_float(&forge, 1.0f);
        lv2_atom_forge_key(&forge, u_barbeat); lv2_atom_forge_float(&forge, 0.0f);
        lv2_atom_forge_key(&forge, u_bar); lv2_atom_forge_long(&forge, 0);
        lv2_atom_forge_key(&forge, u_unit); lv2_atom_forge_int(&forge, 4);
        lv2_atom_forge_key(&forge, u_bpb); lv2_atom_forge_float(&forge, 4.0f);
        lv2_atom_forge_key(&forge, u_bpm); lv2_atom_forge_float(&forge, 120.0f);
        lv2_atom_forge_pop(&forge, &f);
        pos_sent = 1;
    }
    if (frames_total / PERIOD % 9 == 0) {                    /* a note-on every 9 periods, at a frame that moves */
        uint8_t m[3] = {0x90, (uint8_t)(notes_sent % 100), 100};
        lv2_atom_forge_frame_time(&forge, (notes_sent * 37) % PERIOD);
        lv2_atom_forge_atom(&forge, 3, u_midi);
        lv2_atom_forge_write(&forge, m, 3);
        notes_sent++;
    }
    lv2_atom_forge_pop(&forge, &seq_frame);
    d->run(h, PERIOD);
    frames_total += PERIOD;
    t_wall += PERIOD / rate;
    clock_gettime(CLOCK_MONOTONIC, &now);
    w = t_wall - (now.tv_sec + now.tv_nsec * 1e-9);
    if (w > 0) {
        tgt.tv_sec = (time_t)w;
        tgt.tv_nsec = (long)((w - (double)tgt.tv_sec) * 1e9);
        nanosleep(&tgt, 0);
    }
}
static void seconds(double s) { long n = (long)(s * rate / PERIOD + 0.5); while (n-- > 0) period(); }

static char shm_tmp[] = "/tmp/fm1player-shm.XXXXXX";
static void shm_dir_cleanup(void)
{
    char f[256];
    snprintf(f, sizeof f, "%s/fm1player_%d", shm_tmp, (int)getpid());
    unlink(f);
    rmdir(shm_tmp);
}

int main(int argc, char **argv)
{
    void *dl;
    const LV2_Descriptor *(*get)(uint32_t);
    LV2_URID_Map map = {0, map_cb};
    LV2_Feature fmap = {LV2_URID__map, &map};
    const LV2_Feature *feats[] = {&fmap, 0};
    struct timespec now;
    int i, owners[5], bad = 0, changes = 0, ons = 0, f8 = 0, late_before;
    static const int mode[5] = {0, 1, 0, 1, 0};
    static const double len[5] = {3.0, 2.0, 2.0, 2.0, 1.5};
    char line[128];
    FILE *f;
    unsigned ms0 = 0, ms_last = 0;
    if (access("/dev/shm", W_OK) && mkdtemp(shm_tmp)) {
        setenv("FM1_SHM_DIR", shm_tmp, 1);
        atexit(shm_dir_cleanup);
    }
    if (argc > 2) rate = atof(argv[2]);
    dl = dlopen(argc > 1 ? argv[1] : "../fm1player.so", RTLD_NOW);
    if (!dl) { fprintf(stderr, "%s\n", dlerror()); return 2; }
    get = (const LV2_Descriptor * (*)(uint32_t))dlsym(dl, "lv2_descriptor");
    d = get(0);
    fpdbg = (int (*)(int))dlsym(dl, "fm1player_debug");
    if (!fpdbg) { puts("FAIL no debug hook"); return 1; }
    if (system("rm -rf /tmp/kb && mkdir -p /tmp/kb/cores /tmp/kb/data && cp ./mock_core.so /tmp/kb/cores/mock.fm1core")) return 2;
    setenv("FM1_DATA", "/tmp/kb/data", 1);
    u_midi = map_cb(0, LV2_MIDI__MidiEvent);
    u_pos = map_cb(0, LV2_TIME__Position);
    u_speed = map_cb(0, LV2_TIME__speed);
    u_bar = map_cb(0, LV2_TIME__bar);
    u_barbeat = map_cb(0, LV2_TIME__barBeat);
    u_unit = map_cb(0, LV2_TIME__beatUnit);
    u_bpb = map_cb(0, LV2_TIME__beatsPerBar);
    u_bpm = map_cb(0, LV2_TIME__beatsPerMinute);
    lv2_atom_forge_init(&forge, &map);
    h = d->instantiate(d, rate, "/tmp/kb", feats);
    if (!h) { puts("FAIL instantiate"); return 1; }
    d->connect_port(h, 0, &seq);
    d->connect_port(h, 1, L);
    d->connect_port(h, 2, R);
    for (i = 3; i < NPORT; i++) {
        ctl[i] = i == 3 ? 0.7f : ((i >= 5 && i < 11) || i == 25) ? 64.f : 0.f;
        d->connect_port(h, (uint32_t)i, &ctl[i]);
    }
    ctl[P_CLOCK] = 1.0f;                                     /* Transport */
    d->activate(h);
    clock_gettime(CLOCK_MONOTONIC, &now);
    t_wall = now.tv_sec + now.tv_nsec * 1e-9;
    (void)q;
    printf("rate %.0f Hz, %d frames a period: Latency Safe -> Low -> Safe -> Low -> Safe, notes and the clock running\n", rate, PERIOD);
    late_before = 0;
    for (i = 0; i < 5; i++) {
        ctl[P_LATENCY] = (float)mode[i];
        seconds(len[i]);
        owners[i] = fpdbg(7);
        if (i == 0)
            late_before = fpdbg(5);
    }
    ctl[P_LATENCY] = 0.0f;
    seconds(0.2);                                            /* (the last notes reach the core) */
    d->deactivate(h);
    d->cleanup(h);
    for (i = 0; i < 5; i++)
        CHECK(owners[i] == mode[i], "segment %d (%s): the core is run by %s", i, mode[i] ? "Low" : "Safe", owners[i] ? "run()" : "the worker");
    if ((f = fopen("/tmp/kb/tick.log", "r"))) {
        while (fgets(line, sizeof line, f)) {
            unsigned a, b;
            if (sscanf(line, "BAD %u %u", &a, &b) == 2) {
                if (bad++ < 5) printf("  (tick %u where %u was due)\n", a, b);
            } else if (sscanf(line, "%u", &a) == 1) {
                if (changes++ == 0) ms0 = a;
                ms_last = a;
            }
        }
        fclose(f);
    }
    CHECK(bad == 0, "the device clock went on one ms at a time across the switches (%d double / skipped ticks)", bad);
    CHECK(changes == 5, "the core changed hands at each switch: %d threads in turn (want 5: worker, run, worker, run, worker), "
          "first at ms %u, last at ms %u", changes, ms0, ms_last);
    if ((f = fopen("/tmp/kb/midi.log", "r"))) {
        unsigned ms, pkt;
        while (fscanf(f, "%u %x", &ms, &pkt) == 2) {
            if ((pkt & 0xFFFFu) == 0x9009u)
                ons++;
            if ((pkt >> 8 & 0xFFu) == 0xF8u)
                f8++;
        }
        fclose(f);
    }
    CHECK(ons == notes_sent, "every note-on reached the core (%d of %d)", ons, notes_sent);
    CHECK(f8 > 24 * 2 * 9, "the clock ran throughout: %d pulses in ~10.7 s at 120 BPM (~510)", f8);
    printf("  (applied after their device ms: %d in Safe before the first switch, %d in all; Low periods late: %d)\n",
           late_before, fpdbg(5), fpdbg(6));
    CHECK(late_before == 0, "before the first switch nothing came late");
    printf("%s\n", fails ? "FAILED" : "all latency switch checks passed");
    return fails ? 1 : 0;
}
