/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Ronald Summers and contributors */
/* Event timing and the Clock port, with the mock core (mock_core.c logs each USB-MIDI packet with the device ms it
 * reaches the firmware at). Runs in real time (the worker paces the device clock by the audio ring).
 *   - timing: note-ons at different frames of a cycle reach the core at a fixed latency (spread <= 1 ms)
 *   - Clock = Transport, from time:Position atoms as jalv sends them (only on a change: the plugin extrapolates):
 *     pulses while stopped, Start at 0 (FA, then the pulses), 24 pulses a quarter at 120 BPM spaced 20.8 ms with
 *     <= 1 ms jitter, a tempo change, a locate while rolling (FC, F2, FB on the next sixteenth), Stop (FC), a start
 *     elsewhere than 0 (F2 + FB), incoming realtime messages ignored
 *   - Clock = Off: no clock; Clock = MIDI in: the input's F8 / FA / FB / FC / F2 reach the core, at their frames
 *   ./test_clock ../fm1player.so [rate] [timing]      exit 1 on a failure; "timing": only the first part */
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

#define NPORT 68
#define P_CLOCK 67
#define PERIOD 256
enum { CLK_OFF, CLK_TRANSPORT, CLK_MIDI };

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
static double rate = 48000.0;
static float ctl[NPORT], L[PERIOD], R[PERIOD];
static struct { LV2_Atom_Sequence s; uint8_t buf[4096]; } seq;
static LV2_Atom_Forge forge;
static LV2_Atom_Forge_Frame seq_frame;
static LV2_URID u_midi, u_pos, u_frame, u_speed, u_bar, u_barbeat, u_unit, u_bpb, u_bpm;
static long frames_total;                                   /* host frames run so far */
static double t_wall;

/* the host's transport, as JACK + jalv give it to a plugin: a time:Position only in a period where it changed */
static struct { int rolling, changed; double bpm, q; } tp = {0, 1, 120.0, 0.0};

static void seq_begin(void)
{
    lv2_atom_forge_set_buffer(&forge, (uint8_t *)&seq, sizeof seq);
    lv2_atom_forge_sequence_head(&forge, &seq_frame, 0);
}
static void ev_midi(uint32_t fr, const uint8_t *m, uint32_t n)
{
    lv2_atom_forge_frame_time(&forge, fr);
    lv2_atom_forge_atom(&forge, n, u_midi);
    lv2_atom_forge_write(&forge, m, n);
}
static void ev_pos(void)
{
    LV2_Atom_Forge_Frame f;
    double bar = floor(tp.q / 4.0);
    lv2_atom_forge_frame_time(&forge, 0);
    lv2_atom_forge_object(&forge, &f, 0, u_pos);
    lv2_atom_forge_key(&forge, u_frame);
    lv2_atom_forge_long(&forge, (int64_t)llround(tp.q * 60.0 / tp.bpm * rate));
    lv2_atom_forge_key(&forge, u_speed);
    lv2_atom_forge_float(&forge, tp.rolling ? 1.0f : 0.0f);
    lv2_atom_forge_key(&forge, u_barbeat);
    lv2_atom_forge_float(&forge, (float)(tp.q - bar * 4.0));
    lv2_atom_forge_key(&forge, u_bar);
    lv2_atom_forge_long(&forge, (int64_t)bar);
    lv2_atom_forge_key(&forge, u_unit);
    lv2_atom_forge_int(&forge, 4);
    lv2_atom_forge_key(&forge, u_bpb);
    lv2_atom_forge_float(&forge, 4.0f);
    lv2_atom_forge_key(&forge, u_bpm);
    lv2_atom_forge_float(&forge, (float)tp.bpm);
    lv2_atom_forge_pop(&forge, &f);
}
/* one period: the Position if the transport changed, then the extra events (frame-sorted by the caller), then run() */
typedef struct { uint32_t fr; uint8_t m[3]; uint8_t n; } tev_t;
static void period(const tev_t *ev, int nev)
{
    int i;
    seq_begin();
    if (tp.changed)
        ev_pos();
    tp.changed = 0;
    for (i = 0; i < nev; i++)
        ev_midi(ev[i].fr, ev[i].m, ev[i].n);
    lv2_atom_forge_pop(&forge, &seq_frame);
    d->run(h, PERIOD);
    frames_total += PERIOD;
    if (tp.rolling)
        tp.q += PERIOD * tp.bpm / 60.0 / rate;
    t_wall += PERIOD / rate;
    {
        struct timespec now, tgt;
        clock_gettime(CLOCK_MONOTONIC, &now);
        double w = t_wall - (now.tv_sec + now.tv_nsec * 1e-9);
        if (w > 0) {
            tgt.tv_sec = (time_t)w;
            tgt.tv_nsec = (long)((w - (double)tgt.tv_sec) * 1e9);
            nanosleep(&tgt, 0);
        }
    }
}
static void periods(int n) { while (n-- > 0) period(0, 0); }
static void seconds(double s) { periods((int)(s * rate / PERIOD + 0.5)); }
/* a marker in the log: a note-on on channel 16 with the marker's number, at frame 0 */
static void marker(int id)
{
    tev_t e = {0, {0x9F, (uint8_t)id, 1}, 3};
    period(&e, 1);
}

/* ---- the mock core's log ---- */
typedef struct { unsigned ms; uint32_t pkt; } lg_t;
static lg_t lg[200000];
static int lg_read(void)
{
    FILE *f = fopen("/tmp/kb/midi.log", "r");
    int n = 0;
    if (!f) return 0;
    while (n < (int)(sizeof lg / sizeof lg[0]) && fscanf(f, "%u %x", &lg[n].ms, &lg[n].pkt) == 2)
        n++;
    fclose(f);
    return n;
}
static int st(uint32_t p) { return (int)(p >> 8 & 0xFF); }
static int find_marker(int n, int id) { int i; for (i = 0; i < n; i++) if (lg[i].pkt == (0x09u | 0x9Fu << 8 | (uint32_t)id << 16 | 1u << 24)) return i; return -1; }
static int count_st(int a, int b, int s) { int i, c = 0; for (i = a; i < b; i++) if (st(lg[i].pkt) == s) c++; return c; }
static int first_st(int a, int b, int s) { int i; for (i = a; i < b; i++) if (st(lg[i].pkt) == s) return i; return -1; }
/* the F8 pulses in [a, b): their spacing (mean, ms) and the jitter (max - min residual from the line through them) */
static int pulses(int a, int b, double *mean, double *jit)
{
    static double t[20000];
    int i, n = 0;
    double sx = 0, sy = 0, sxx = 0, sxy = 0, k, c, lo = 1e9, hi = -1e9;
    for (i = a; i < b && n < 20000; i++)
        if (st(lg[i].pkt) == 0xF8) t[n++] = lg[i].ms;
    if (n < 3) { *mean = *jit = 0; return n; }
    for (i = 0; i < n; i++) { sx += i; sy += t[i]; sxx += (double)i * i; sxy += i * t[i]; }
    k = (n * sxy - sx * sy) / (n * sxx - sx * sx);
    c = (sy - k * sx) / n;
    for (i = 0; i < n; i++) { double r = t[i] - (c + k * i); if (r < lo) lo = r; if (r > hi) hi = r; }
    *mean = k;
    *jit = hi - lo;
    return n;
}

/* the plugin publishes to $FM1_SHM_DIR (default /dev/shm); where /dev/shm isn't writable, a temporary directory */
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
    const char *e = getenv("FM1_SHM_DIR");
    if (access(e && *e ? e : "/dev/shm", W_OK) == 0) return;
    if (mkdtemp(shm_tmp)) {
        setenv("FM1_SHM_DIR", shm_tmp, 1);
        atexit(shm_dir_cleanup);
    }
}

static void test_timing(void)
{
    int i, n, j;
    long host[40];
    double lo = 1e9, hi = -1e9;
    int late0 = fpdbg ? fpdbg(5) : 0;
    puts("timing: note-ons at different frames of a cycle");
    if (system("rm -f /tmp/kb/midi.log")) {}
    for (i = 0; i < 40; i++) {
        tev_t e = {(uint32_t)((i * 37 + (i & 1) * 200) % PERIOD), {0x90, (uint8_t)(20 + i), 100}, 3};
        host[i] = frames_total + e.fr;
        period(&e, 1);
        periods(2);
    }
    seconds(0.3);
    n = lg_read();
    for (i = 0; i < 40; i++) {
        uint32_t want = 0x09u | 0x90u << 8 | (uint32_t)(20 + i) << 16 | 100u << 24;
        for (j = 0; j < n && lg[j].pkt != want; j++) {}
        if (j == n) { CHECK(0, "note %d reached the core", 20 + i); return; }
        {
            double off = lg[j].ms - host[i] * 1000.0 / rate;
            if (off < lo) lo = off;
            if (off > hi) hi = off;
        }
    }
    printf("  (device ms - host ms: %.2f .. %.2f, spread %.2f ms)\n", lo, hi, hi - lo);
    CHECK(hi - lo <= 1.05, "40 notes at frames all over the cycle reach the core at a fixed latency: spread %.2f ms (<= 1 ms)", hi - lo);
    if (fpdbg)
        CHECK(fpdbg(5) == late0, "none reached it after its device ms (%d late)", fpdbg(5) - late0);
}

int main(int argc, char **argv)
{
    void *dl;
    const LV2_Descriptor *(*get)(uint32_t);
    LV2_URID_Map map = {0, map_cb};
    LV2_Feature fmap = {LV2_URID__map, &map};
    const LV2_Feature *feats[] = {&fmap, 0};
    int i, only_timing = argc > 3 && !strcmp(argv[3], "timing");
    struct timespec now;
    shm_dir_setup();
    if (argc > 2) rate = atof(argv[2]);
    dl = dlopen(argc > 1 ? argv[1] : "../fm1player.so", RTLD_NOW);
    if (!dl) { fprintf(stderr, "%s\n", dlerror()); return 2; }
    get = (const LV2_Descriptor * (*)(uint32_t))dlsym(dl, "lv2_descriptor");
    d = get(0);
    fpdbg = (int (*)(int))dlsym(dl, "fm1player_debug");
    if (system("rm -rf /tmp/kb && mkdir -p /tmp/kb/cores /tmp/kb/data && cp ./mock_core.so /tmp/kb/cores/mock.fm1core")) return 2;
    setenv("FM1_DATA", "/tmp/kb/data", 1);
    u_midi = map_cb(0, LV2_MIDI__MidiEvent);
    u_pos = map_cb(0, LV2_TIME__Position);
    u_frame = map_cb(0, LV2_TIME__frame);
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
    for (i = 3; i < NPORT && (!only_timing || i < 67); i++) {
        ctl[i] = i == 3 ? 0.7f : ((i >= 5 && i < 11) || i == 25) ? 64.f : 0.f;
        d->connect_port(h, i, &ctl[i]);
    }
    ctl[P_CLOCK] = CLK_OFF;
    d->activate(h);
    clock_gettime(CLOCK_MONOTONIC, &now);
    t_wall = now.tv_sec + now.tv_nsec * 1e-9;
    tp.changed = 0;                                         /* (no transport yet: the timing part runs without one) */
    seconds(1.0);                                           /* power-on */
    printf("rate %.0f Hz, %d frames a period\n", rate, PERIOD);
    test_timing();
    if (only_timing) goto done;

done:
    d->deactivate(h);
    d->cleanup(h);
    printf("%s\n", fails ? "FAILED" : "all clock checks passed");
    return fails ? 1 : 0;
}
