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
 *   - Latency = Low ("low"): the same, with the core run inline in run() (the plugin says it has it: debug 7)
 *   ./test_clock ../fm1player.so [rate] [timing] [low]      exit 1 on a failure; "timing": only the first part */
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
    seconds(0.06);                                          /* (it reaches the core FP_LAT later: wait for it) */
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

static int seg_a, seg_b;                                    /* the log lines between two markers */
static int seg(int m1, int m2)
{
    int n = lg_read();
    seg_a = find_marker(n, m1);
    seg_b = find_marker(n, m2);
    if (seg_a < 0 || seg_b < 0) { CHECK(0, "markers %d and %d in the log", m1, m2); seg_a = seg_b = 0; return 0; }
    return 1;
}
static int idx_st_after(int from, int s) { return first_st(from, seg_b, s); }
static void transport_to(double q) { while (tp.q < q - 1e-9) period(0, 0); }

static void test_transport(void)
{
    double mean, jit, q3;
    int n, i, a, b, c;
    puts("Clock = Transport:");
    ctl[P_CLOCK] = CLK_TRANSPORT;
    tp.rolling = 0; tp.q = 0; tp.bpm = 120; tp.changed = 1;
    period(0, 0);
    marker(1);
    seconds(1.0);
    marker(2);
    if (seg(1, 2)) {
        n = pulses(seg_a, seg_b, &mean, &jit);
        CHECK(n >= 48 && n <= 54, "stopped: the pulses run on at the tempo (%d in 1.06 s at 120 BPM, want ~51)", n);
        CHECK(fabs(mean - 20.833) < 0.1 && jit <= 1.1, "  spaced %.3f ms (20.833), jitter %.2f ms", mean, jit);
        CHECK(count_st(seg_a, seg_b, 0xFA) + count_st(seg_a, seg_b, 0xFB) + count_st(seg_a, seg_b, 0xFC) == 0, "  no start / stop");
    }
    tp.rolling = 1; tp.changed = 1;                         /* start at 0 */
    transport_to(8.0);
    q3 = tp.q;
    marker(3);
    tp.bpm = 150; tp.changed = 1;                           /* a tempo change */
    seconds(2.0);
    marker(4);
    if (seg(2, 3)) {
        a = idx_st_after(seg_a, 0xFA);
        b = a >= 0 ? idx_st_after(a, 0xF8) : -1;
        CHECK(a >= 0 && count_st(seg_a, seg_b, 0xFA) == 1, "start at 0: one Start (FA)");
        CHECK(a >= 0 && b == a + 1 && lg[b].ms == lg[a].ms, "  pulse 0 with it (FA at line %d ms %u, first F8 at line %d ms %u)", a, a >= 0 ? lg[a].ms : 0, b, b >= 0 ? lg[b].ms : 0);
        n = pulses(a, seg_b, &mean, &jit);
        CHECK(abs(n - (int)ceil(q3 * 24.0 - 1e-9)) <= 1, "  24 pulses a quarter: %d for %.3f quarters (want %d)", n, q3, (int)ceil(q3 * 24.0 - 1e-9));
        CHECK(fabs(mean - 20.833) < 0.05 && jit <= 1.1, "  at 120 BPM spaced %.3f ms (20.833), jitter %.2f ms (<= 1, + the resampler's sub-sample)", mean, jit);
    }
    if (seg(3, 4)) {
        for (i = seg_a, c = 0; i < seg_b && c < 6; i++)       /* (from the 6th pulse on: the change is 60 ms in) */
            if (st(lg[i].pkt) == 0xF8) c++;
        n = pulses(i, seg_b, &mean, &jit);
        CHECK(n >= 114 && n <= 120, "tempo 150 BPM: %d pulses in the next 2 s (want ~117)", n);
        CHECK(fabs(mean - 16.667) < 0.05 && jit <= 1.1, "  spaced %.3f ms (16.667), jitter %.2f ms", mean, jit);
        CHECK(count_st(seg_a, seg_b, 0xFA) + count_st(seg_a, seg_b, 0xFB) + count_st(seg_a, seg_b, 0xFC) + count_st(seg_a, seg_b, 0xF2) == 0, "  no start / stop / position");
    }
    tp.q = 20.3; tp.changed = 1;                            /* a locate while rolling */
    seconds(1.0);
    marker(5);
    if (seg(4, 5)) {
        a = idx_st_after(seg_a, 0xFC);
        b = idx_st_after(seg_a, 0xF2);
        c = idx_st_after(seg_a, 0xFB);
        CHECK(a >= 0 && b > a && c > b, "locate while rolling: Stop, Song Position, Continue in that order (lines %d %d %d)", a, b, c);
        if (b >= 0)
            CHECK((lg[b].pkt >> 16 & 0x7F) + 128 * (lg[b].pkt >> 24 & 0x7F) == 82, "  Song Position 82 (the next sixteenth after quarter 20.3; got %u)", (lg[b].pkt >> 16 & 0x7F) + 128 * (lg[b].pkt >> 24 & 0x7F));
        if (b >= 0 && c >= 0) {
            CHECK(count_st(b, c, 0xF8) == 4, "  the pulses of the host's grid before it (%d, want 4)", count_st(b, c, 0xF8));
            CHECK(c + 1 < seg_b && st(lg[c + 1].pkt) == 0xF8 && lg[c + 1].ms == lg[c].ms, "  Continue with the sixteenth's pulse");
            CHECK(fabs((double)(lg[c].ms - lg[b].ms) - 80.0) <= 1.5, "  Continue %u ms after the locate (0.2 quarters at 150 BPM: 80 ms)", lg[c].ms - lg[b].ms);
            n = pulses(c, seg_b, &mean, &jit);
            CHECK(fabs(mean - 16.667) < 0.1 && jit <= 1.1, "  then spaced %.3f ms, jitter %.2f ms", mean, jit);
        }
    }
    tp.rolling = 0; tp.changed = 1;                         /* stop */
    seconds(0.5);
    marker(6);
    if (seg(5, 6)) {
        n = pulses(seg_a, seg_b, &mean, &jit);
        CHECK(count_st(seg_a, seg_b, 0xFC) == 1 && count_st(seg_a, seg_b, 0xFA) + count_st(seg_a, seg_b, 0xFB) == 0, "stop: one Stop (FC)");
        CHECK(n >= 31 && n <= 37 && fabs(mean - 16.667) < 0.2, "  the pulses run on (%d in 0.56 s, want ~34; spaced %.3f ms)", n, mean);
    }
    tp.q = 2.3; tp.changed = 1;                             /* a locate while stopped, then a start there */
    seconds(0.2);
    tp.rolling = 1; tp.changed = 1;
    seconds(1.0);
    marker(7);
    if (seg(6, 7)) {
        a = idx_st_after(seg_a, 0xF2);
        b = a >= 0 ? idx_st_after(a + 1, 0xF2) : -1;
        c = idx_st_after(seg_a, 0xFB);
        CHECK(a >= 0 && (lg[a].pkt >> 16 & 0x7F) == 9, "locate while stopped: Song Position 9 (quarter 2.3)");
        CHECK(b > a && (lg[b].pkt >> 16 & 0x7F) == 10 && c > b, "start at quarter 2.3: Song Position 10, then Continue");
        CHECK(count_st(seg_a, seg_b, 0xFA) == 0, "  no Start (FA): not at 0");
        if (b >= 0 && c >= 0)
            CHECK(fabs((double)(lg[c].ms - lg[b].ms) - 0.2 / 2.5 * 1000.0) <= 1.5, "  Continue on the sixteenth (%u ms on, want 80)", lg[c].ms - lg[b].ms);
    }
    {                                                       /* realtime messages on the input: ignored in Transport */
        tev_t e[4] = {{10, {0xFA}, 1}, {20, {0xFB}, 1}, {30, {0xFC}, 1}, {40, {0xF2, 0x52, 0x09}, 3}};
        period(e, 4);
        seconds(0.3);
        marker(8);
        if (seg(7, 8))
            CHECK(count_st(seg_a, seg_b, 0xFA) + count_st(seg_a, seg_b, 0xFB) + count_st(seg_a, seg_b, 0xFC) + count_st(seg_a, seg_b, 0xF2) == 0, "the input's Start / Continue / Stop / Song Position are dropped");
    }
    (void)i;
}

static void test_off_and_midi_in(void)
{
    double mean, jit;
    int i, a, n, j;
    long host[30];
    double lo = 1e9, hi = -1e9;
    puts("Clock = Off:");
    ctl[P_CLOCK] = CLK_OFF;                                 /* (the transport still rolls) */
    seconds(0.5);
    {
        tev_t e[2] = {{10, {0xF8}, 1}, {50, {0xFA}, 1}};
        period(e, 2);
    }
    seconds(0.3);
    marker(9);
    if (seg(8, 9)) {
        a = idx_st_after(seg_a, 0xFC);
        CHECK(a >= 0 && count_st(seg_a, seg_b, 0xFC) == 1, "switched off while rolling: one Stop");
        CHECK(a >= 0 && count_st(a, seg_b, 0xF8) == 0 && count_st(seg_a, seg_b, 0xFA) == 0, "  then no pulses at all (the input's neither)");
    }
    puts("Clock = MIDI in:");
    ctl[P_CLOCK] = CLK_MIDI;
    period(0, 0);
    {
        tev_t e1[2] = {{0, {0xF2, 0x05, 0x01}, 3}, {7, {0xFA}, 1}};
        period(e1, 2);
    }
    for (i = 0; i < 30; i++) {                              /* pulses at frames all over the cycle */
        tev_t e = {(uint32_t)((i * 53) % PERIOD), {0xF8}, 1};
        host[i] = frames_total + e.fr;
        period(&e, 1);
        periods(3);
    }
    {
        tev_t e2[2] = {{100, {0xFC}, 1}, {120, {0xFB}, 1}};
        period(e2, 2);
    }
    seconds(0.2);
    marker(10);
    if (seg(9, 10)) {
        a = idx_st_after(seg_a, 0xF2);
        CHECK(a >= 0 && lg[a].pkt == (0x03u | 0xF2u << 8 | 0x05u << 16 | 0x01u << 24), "Song Position passed whole (CIN 3: %08x)", a >= 0 ? lg[a].pkt : 0);
        CHECK(a >= 0 && idx_st_after(a, 0xFA) == a + 1, "  then Start");
        n = pulses(seg_a, seg_b, &mean, &jit);
        CHECK(n == 30, "the input's 30 pulses, no others (%d)", n);
        for (i = 0, j = seg_a; i < 30 && j >= 0; i++, j = idx_st_after(j + 1, 0xF8)) {
            j = idx_st_after(j, 0xF8);
            if (j < 0) break;
            double off = lg[j].ms - host[i] * 1000.0 / rate;
            if (off < lo) lo = off;
            if (off > hi) hi = off;
        }
        CHECK(hi - lo <= 1.05, "  at their frames: device ms - host ms spread %.2f ms", hi - lo);
        CHECK(count_st(seg_a, seg_b, 0xFC) == 1 && count_st(seg_a, seg_b, 0xFB) == 1 && idx_st_after(seg_a, 0xFC) < idx_st_after(seg_a, 0xFB), "  Stop, Continue");
    }
}

int main(int argc, char **argv)
{
    void *dl;
    const LV2_Descriptor *(*get)(uint32_t);
    LV2_URID_Map map = {0, map_cb};
    LV2_Feature fmap = {LV2_URID__map, &map};
    const LV2_Feature *feats[] = {&fmap, 0};
    int i, only_timing = 0, low = 0;
    struct timespec now;
    shm_dir_setup();
    for (i = 3; i < argc; i++) {
        only_timing |= !strcmp(argv[i], "timing");
        low |= !strcmp(argv[i], "low");
    }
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
    for (i = 3; i < NPORT; i++) {
        if (only_timing && i == P_CLOCK)
            continue;                                       /* (the timing part: no Clock port, as before it existed) */
        ctl[i] = i == 3 ? 0.7f : ((i >= 5 && i < 11) || i == 25) ? 64.f : 0.f;
        d->connect_port(h, i, &ctl[i]);
    }
    ctl[P_CLOCK] = CLK_OFF;
    ctl[P_LATENCY] = low ? 1.f : 0.f;
    d->activate(h);
    clock_gettime(CLOCK_MONOTONIC, &now);
    t_wall = now.tv_sec + now.tv_nsec * 1e-9;
    tp.changed = 0;                                         /* (no transport yet: the timing part runs without one) */
    seconds(3.0);                                           /* power-on (and the boot time, after which the clock would
                                                             * tell the firmware the transport) */
    printf("rate %.0f Hz, %d frames a period, Latency %s\n", rate, PERIOD, low ? "Low" : "Safe");
    if (fpdbg)
        CHECK(fpdbg(7) == low, "the core is run by %s", low ? "run() (Low)" : "the worker (Safe)");
    test_timing();
    if (only_timing) goto done;
    test_transport();
    test_off_and_midi_in();
    if (fpdbg)
        CHECK(fpdbg(5) == 0, "nothing reached the core after its device ms (%d late)", fpdbg(5));
    if (fpdbg && low)
        printf("  (Low: %d periods took longer than a period)\n", fpdbg(6));
done:
    d->deactivate(h);
    d->cleanup(h);
    printf("%s\n", fails ? "FAILED" : "all clock checks passed");
    return fails ? 1 : 0;
}
