/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Ronald Summers and contributors */
/* How far one firmware's worker falls behind real time, through the plugin itself: loads fm1player-burst.so (the plugin
 * built with -DFM1_BURST_STATS, fm1burst.h), chooses the core through the LV2 state (as a preset does), and calls run()
 * in real time as JACK does (a period of -p frames at -r Hz, on a SCHED_FIFO thread if it may: PipeWire's data loop
 * runs at FIFO 83; the worker is created by activate() before that, so it runs as jalv's: SCHED_OTHER, nice 0). Then the
 * phases, each with its own stats (wall time per device ms, the backlog, the lowest ring fill, underruns) and the CPU
 * load meanwhile (this process, zynthian's UI, the engines, PipeWire, the whole system):
 *   boot     power-on until -b seconds of device time (the ring fills for the first time: those underruns are by
 *            design, "primed" counts the ones after it was first full)
 *   idle     the home screen
 *   notes    a chord and a fast run of notes through MIDI; the second half with Notes as keys (the panel's keys light)
 *   preset   a patch change (the LV2 state, as zynthian's preset list) every 4 s, notes beside
 *   knobs    the knob ports turned (K1..K4, now and then Select and Algorithm): the screen redraws; notes beside
 *   seq      Clock = Transport at 120 BPM (time:Position, as jalv sends it); the second half with PLAY pressed
 *   ./core_burst [-p 256] [-r 48000] [-t 60] [-b 10] [-f 83] [-P boot,idle,...] [-L] ../fm1player-burst.so <core id>
 * (options first: musl's getopt stops at the first operand). -L: Latency = Low, the core runs inline in run(); low_late
 * counts the periods whose inline device ms took longer than the period (an xrun in JACK), owner says who ran it.
 * Prints one line per phase (key=value), with the device ms of each host period summed (pcpu: their thread CPU time;
 * pcore: tick + frame + idle + audio, wall): what running the core inline in run() would cost. $FM1_CORES: the cores folder; $FM1_DATA: the flash folder (a copy: the
 * firmwares' flash is written); $FM1_AR_TARGET: the ring's target in frames (44.1 kHz) instead of 1536.
 * Not part of make test (it needs the built cores and a minute per phase). */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>
#include <time.h>
#include <unistd.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <lv2/core/lv2.h>
#include <lv2/atom/atom.h>
#include <lv2/atom/forge.h>
#include <lv2/atom/util.h>
#include <lv2/urid/urid.h>
#include <lv2/midi/midi.h>
#include <lv2/time/time.h>
#include <lv2/state/state.h>
#include "../fm1core.h"
#include "../fm1burst.h"

#define NPORT 69
#define P_LEVEL 3
#define P_NOTES 4
#define P_ENC0 5                                            /* select algorithm k1..k4 */
#define P_BTN0 11
#define P_PRESETS 25
#define P_HOLD0 26
#define P_KEY0 40
#define P_CLOCK 67
#define P_LATENCY 68
#define MAXP 4096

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

static const LV2_Descriptor *d;
static LV2_Handle h;
static int (*fpdbg)(int);
static void (*fpburst)(fm1burst_t *, int);
static double rate = 48000.0;
static uint32_t period_n = 256;
static float ctl[NPORT], *L, *R;
static struct { LV2_Atom_Sequence s; uint8_t buf[8192]; } seq;
static LV2_Atom_Forge forge;
static LV2_Atom_Forge_Frame seq_frame;
static LV2_URID u_midi, u_pos, u_frame, u_speed, u_bar, u_barbeat, u_unit, u_bpb, u_bpm;
static long periods_run, late_periods;
static double late_max_us;
static struct timespec next_t;
static double sumsq, peak;
static long nsamp;

/* the host's transport: a time:Position only in a period where it changed (jalv) */
static struct { int rolling, changed; double bpm, q; } tp = {0, 1, 120.0, 0.0};

static double now_us(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1e6 + (double)t.tv_nsec * 1e-3;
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

/* this period's MIDI (frame-sorted by the caller) */
typedef struct { uint32_t fr; uint8_t m[3]; } tev_t;
static tev_t evq[64];
static int nev;
static void midi(uint32_t fr, uint8_t a, uint8_t b, uint8_t c)
{
    if (nev < 64) {
        evq[nev].fr = fr < period_n ? fr : period_n - 1;
        evq[nev].m[0] = a; evq[nev].m[1] = b; evq[nev].m[2] = c;
        nev++;
    }
}

static volatile uint32_t *shm_word;                         /* the shm header's reader word (-W) */
static int watched;                                         /* -W: a reader shows the screen (bumps that word) */
/* one period: the Position if the transport changed, the MIDI, run(); then wait for the next period's time */
static void period(void)
{
    int i;
    uint32_t k;
    double late;
    lv2_atom_forge_set_buffer(&forge, (uint8_t *)&seq, sizeof seq);
    lv2_atom_forge_sequence_head(&forge, &seq_frame, 0);
    if (tp.changed)
        ev_pos();
    tp.changed = 0;
    for (i = 0; i < nev; i++) {
        lv2_atom_forge_frame_time(&forge, evq[i].fr);
        lv2_atom_forge_atom(&forge, 3, u_midi);
        lv2_atom_forge_write(&forge, evq[i].m, 3);
    }
    nev = 0;
    lv2_atom_forge_pop(&forge, &seq_frame);
    d->run(h, period_n);
    for (k = 0; k < period_n; k++) {
        double v = fabs(L[k]) > fabs(R[k]) ? fabs(L[k]) : fabs(R[k]);
        sumsq += (double)L[k] * L[k] + (double)R[k] * R[k];
        if (v > peak)
            peak = v;
    }
    nsamp += 2 * period_n;
    periods_run++;
    if (watched && shm_word && periods_run % (long)(0.25 * rate / period_n + 1) == 0)
        __atomic_store_n(shm_word, *shm_word + 1u, __ATOMIC_RELAXED);
    if (tp.rolling)
        tp.q += period_n * tp.bpm / 60.0 / rate;
    next_t.tv_nsec += (long)llround(period_n * 1e9 / rate);
    while (next_t.tv_nsec >= 1000000000L) {
        next_t.tv_nsec -= 1000000000L;
        next_t.tv_sec++;
    }
    late = now_us() - ((double)next_t.tv_sec * 1e6 + (double)next_t.tv_nsec * 1e-3);
    if (late > 0) {                                         /* run() came late (a period's work, or this thread was held):
                                                             * JACK would xrun and go on from now, not catch up */
        late_periods++;
        if (late > late_max_us)
            late_max_us = late;
        clock_gettime(CLOCK_MONOTONIC, &next_t);
    } else {
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next_t, 0);
    }
}
static long periods_of(double s) { return (long)(s * rate / period_n + 0.5); }

/* the LV2 state, as a preset sets it: the firmware's id and the patch */
static const char *st_id;
static int32_t st_patch;
static const void *st_get(LV2_State_Handle sh, uint32_t key, size_t *size, uint32_t *type, uint32_t *flags)
{
    (void)sh; (void)flags;
    if (key == map_cb(0, "urn:fm1player:lv2#firmware_id")) {
        *size = strlen(st_id) + 1;
        *type = map_cb(0, LV2_ATOM__String);
        return st_id;
    }
    if (key == map_cb(0, "urn:fm1player:lv2#patch")) {
        *size = 4;
        *type = map_cb(0, LV2_ATOM__Int);
        return &st_patch;
    }
    return 0;
}
static void choose(const char *id, int patch)
{
    const LV2_State_Interface *si = (const LV2_State_Interface *)d->extension_data(LV2_STATE__interface);
    st_id = id;
    st_patch = patch;
    if (si)
        si->restore(h, st_get, 0, 0, 0);
}

/* ---- CPU load: /proc/stat and each process's utime + stime, by group ---- */
enum { G_SELF, G_UI, G_ENGINES, G_PW, G_OTHER, G_N };
static const char *gname[G_N] = {"self", "zynthian_ui", "engines", "pipewire", "other"};
typedef struct { int pid, g; unsigned long long t; } pt_t;
typedef struct { unsigned long long busy, total; pt_t p[MAXP]; int np; double wall; } snap_t;
static int pgroup(int pid)
{
    char path[64], comm[64] = "", cmd[512] = "";
    FILE *f;
    size_t n;
    if (pid == getpid())
        return G_SELF;
    snprintf(path, sizeof path, "/proc/%d/comm", pid);
    if ((f = fopen(path, "r"))) {
        if (fgets(comm, sizeof comm, f))
            comm[strcspn(comm, "\n")] = 0;
        fclose(f);
    }
    snprintf(path, sizeof path, "/proc/%d/cmdline", pid);
    if ((f = fopen(path, "r"))) {
        n = fread(cmd, 1, sizeof cmd - 1, f);
        for (size_t i = 0; i < n; i++)
            if (!cmd[i]) cmd[i] = ' ';
        cmd[n] = 0;
        fclose(f);
    }
    if (strstr(cmd, "zynthian_qt_main") || strstr(cmd, "zynthian_main"))
        return G_UI;
    if (!strncmp(comm, "pipewire", 8) || !strcmp(comm, "wireplumber"))
        return G_PW;
    if (!strncmp(comm, "jalv", 4) || !strcmp(comm, "zynaddsubfx") || !strncmp(comm, "sfizz", 5) || !strcmp(comm, "fluidsynth")
        || !strcmp(comm, "setBfree") || !strcmp(comm, "linuxsampler") || !strcmp(comm, "mod-host") || !strcmp(comm, "zynthbox")
        || !strncmp(comm, "aeolus", 6) || !strncmp(comm, "pianoteq", 8) || !strncmp(comm, "zynseq", 6))
        return G_ENGINES;
    return G_OTHER;
}
static unsigned long long ptime(int pid)
{
    char path[64], buf[1024], *p;
    FILE *f;
    unsigned long long ut = 0, st = 0;
    snprintf(path, sizeof path, "/proc/%d/stat", pid);
    if (!(f = fopen(path, "r")))
        return 0;
    if (!fgets(buf, sizeof buf, f)) {
        fclose(f);
        return 0;
    }
    fclose(f);
    if (!(p = strrchr(buf, ')')))
        return 0;
    /* after ") ": state ppid pgrp session tty tpgid flags minflt cminflt majflt cmajflt utime stime */
    if (sscanf(p + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu", &ut, &st) != 2)
        return 0;
    return ut + st;
}
static void snap(snap_t *s)
{
    FILE *f = fopen("/proc/stat", "r");
    unsigned long long v[10] = {0};
    DIR *dir;
    struct dirent *e;
    s->busy = s->total = 0;
    if (f) {
        if (fscanf(f, "cpu %llu %llu %llu %llu %llu %llu %llu %llu", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7]) == 8) {
            int i;
            for (i = 0; i < 8; i++)
                s->total += v[i];
            s->busy = s->total - v[3] - v[4];               /* - idle - iowait */
        }
        fclose(f);
    }
    s->np = 0;
    if ((dir = opendir("/proc"))) {
        while ((e = readdir(dir)) && s->np < MAXP) {
            int pid = atoi(e->d_name);
            if (pid <= 0)
                continue;
            s->p[s->np].pid = pid;
            s->p[s->np].g = pgroup(pid);
            s->p[s->np].t = ptime(pid);
            s->np++;
        }
        closedir(dir);
    }
    s->wall = now_us();
}
static void load_line(const snap_t *a, char *out, size_t n)
{
    snap_t b;
    double g[G_N] = {0}, hz = (double)sysconf(_SC_CLK_TCK), secs;
    int i, j, k;
    size_t o;
    snap(&b);
    secs = (b.wall - a->wall) * 1e-6;
    for (i = 0; i < b.np; i++)
        for (j = 0; j < a->np; j++)
            if (a->p[j].pid == b.p[i].pid) {
                if (b.p[i].t >= a->p[j].t)
                    g[b.p[i].g] += (double)(b.p[i].t - a->p[j].t);
                break;
            }
    o = (size_t)snprintf(out, n, "sys_busy=%.1f%%", b.total > a->total ? 100.0 * (double)(b.busy - a->busy) / (double)(b.total - a->total) : 0.0);
    for (k = 0; k < G_N && o < n; k++)
        o += (size_t)snprintf(out + o, n - o, " cpu_%s=%.1f%%", gname[k], secs > 0 ? 100.0 * g[k] / hz / secs : 0.0);
}

static double pcth(const uint32_t *hist, uint64_t n, double q)
{
    uint64_t want = (uint64_t)ceil(q * (double)n), c = 0;
    uint32_t i;
    if (!n)
        return 0;
    for (i = 0; i < BURST_NBIN; i++) {
        c += hist[i];
        if (c >= want)
            return (i + 1u) * (double)BURST_BIN_US / 1000.0;   /* the bin's upper edge, ms */
    }
    return BURST_NBIN * (double)BURST_BIN_US / 1000.0;
}
static double pct(const fm1burst_t *b, double q) { return pcth(b->hist, b->n, q); }

static const char *core;
static const char *ws_name(int w) { return w == 0 ? "other" : w == 1 ? "nice" : w == 2 ? "uclamp" : w == 3 ? "fifo" : "-"; }
static snap_t s0;
static long p0, late0;
static int ms0, und0, lowlate0;
static void phase_begin(void)
{
    fm1burst_t b;
    snap(&s0);                                              /* (first: scanning /proc holds this thread for a while) */
    clock_gettime(CLOCK_MONOTONIC, &next_t);
    fpburst(&b, 1);
    sumsq = 0; peak = 0; nsamp = 0;
    late_max_us = 0;
    late0 = late_periods;
    p0 = periods_run;
    ms0 = fpdbg(1);
    und0 = fpdbg(2);
    lowlate0 = fpdbg(6);
}
static void phase_end(const char *name)
{
    fm1burst_t b;
    char ld[512];
    double secs = (double)(periods_run - p0) * period_n / rate;
    uint32_t mf, mfp;
    fpburst(&b, 0);
    load_line(&s0, ld, sizeof ld);
    mf = b.min_fill == ~0u ? 0 : b.min_fill;
    mfp = b.min_fill_primed == ~0u ? 0 : b.min_fill_primed;
    printf("core=%s phase=%s secs=%.1f dev_ms=%d n=%llu n_frame=%llu p50=%.2f p99=%.2f p999=%.2f max=%.3f max_cpu=%.3f "
           "max_at=%u max_frame=%d max_parts=%.3f/%.3f/%.3f/%.3f/%.3f mean=%.3f mean_cpu=%.3f mean_parts=%.4f/%.4f/%.4f/%.4f/%.4f "
           "per_ms=%.3f np=%llu pcpu_p50=%.2f pcpu_p99=%.2f pcpu_p999=%.2f pcpu_max=%.3f pcore_p50=%.2f pcore_p99=%.2f "
           "pcore_p999=%.2f pcore_max=%.3f pmax_parts=%.3f/%.3f/%.3f/%.3f/%.3f pmax_nms=%u pmax_nframe=%u "
           "max_frame_part=%.3f max_idle_part=%.3f max_publish=%.3f "
           "max_debt=%.3f behind_run=%u over_run=%u wake_late_max=%.3f open_ms=%.1f boots=%u "
           "ar_target=%u min_fill=%u min_fill_ms=%.2f min_fill_primed=%u min_fill_primed_ms=%.2f drawdown=%u drawdown_ms=%.2f "
           "params_mean=%.4f params_max=%.3f worker_sched=%s watched=%d "
           "underruns=%u underruns_primed=%u fp_underruns=%d late_periods=%ld late_max=%.3f low_late=%d owner=%d rms=%.4f peak=%.3f %s\n",
           core, name, secs, fpdbg(1) - ms0, (unsigned long long)b.n, (unsigned long long)b.n_frame,
           pct(&b, 0.5), pct(&b, 0.99), pct(&b, 0.999), b.max_us / 1000.0, b.max_cpu_us / 1000.0, b.max_ms, b.max_frame,
           b.max_part_us[0] / 1000.0, b.max_part_us[1] / 1000.0, b.max_part_us[2] / 1000.0, b.max_part_us[3] / 1000.0,
           b.max_part_us[4] / 1000.0,
           b.n ? b.sum_us / (double)b.n / 1000.0 : 0, b.n ? b.sum_cpu_us / (double)b.n / 1000.0 : 0,
           b.n ? b.part_us[0] / (double)b.n / 1000.0 : 0, b.n ? b.part_us[1] / (double)b.n / 1000.0 : 0,
           b.n ? b.part_us[2] / (double)b.n / 1000.0 : 0, b.n ? b.part_us[3] / (double)b.n / 1000.0 : 0,
           b.n ? b.part_us[4] / (double)b.n / 1000.0 : 0,
           b.period_us / 1000.0, (unsigned long long)b.np, pcth(b.phist_cpu, b.np, 0.5), pcth(b.phist_cpu, b.np, 0.99),
           pcth(b.phist_cpu, b.np, 0.999), b.pmax_cpu_us / 1000.0, pcth(b.phist_core, b.np, 0.5),
           pcth(b.phist_core, b.np, 0.99), pcth(b.phist_core, b.np, 0.999), b.pmax_core_us / 1000.0,
           b.pmax_part_us[0] / 1000.0, b.pmax_part_us[1] / 1000.0, b.pmax_part_us[2] / 1000.0, b.pmax_part_us[3] / 1000.0,
           b.pmax_part_us[4] / 1000.0, b.pmax_nms, b.pmax_nframe,
           b.max_frame_part_us / 1000.0, b.max_idle_part_us / 1000.0, b.max_publish_us / 1000.0,
           b.max_debt_us / 1000.0, b.max_behind, b.max_over, b.max_wake_late_us / 1000.0, b.open_us / 1000.0, b.boots,
           b.ar_target, mf, mf / 44.1, mfp, mfp / 44.1, b.ar_target > mfp ? b.ar_target - mfp : 0,
           b.ar_target > mfp ? (b.ar_target - mfp) / 44.1 : 0.0,
           b.n ? b.params_sum_us / (double)b.n / 1000.0 : 0, b.params_max_us / 1000.0, ws_name(fpdbg(8)), watched,
           b.underruns, b.underruns_primed, fpdbg(2) - und0, late_periods - late0, late_max_us / 1000.0, fpdbg(6) - lowlate0, fpdbg(7),
           nsamp ? sqrt(sumsq / (double)nsamp) : 0, peak, ld);
    fflush(stdout);
}

/* ---- the workloads ---- */
static void ph_idle(double s)
{
    long i, n = periods_of(s);
    for (i = 0; i < n; i++)
        period();
}
/* a chord (C E G, 2 s on, 0.5 s off) and a run of sixteenths at 160 BPM (94 ms, gate 60 ms) through MIDI; the second
 * half with Notes as keys, in the keys' range (53..79) */
static void ph_notes(double s)
{
    long i, n = periods_of(s);
    double fpms = rate / 1000.0;
    static const uint8_t run[8] = {72, 74, 76, 79, 77, 74, 71, 67};
    for (i = 0; i < n; i++) {
        double t0 = (double)i * period_n / fpms, t1 = t0 + period_n / fpms;   /* ms of this period */
        int keys = i >= n / 2;
        double t;
        if (keys != (ctl[P_NOTES] >= 0.5f)) {
            midi(0, 0xB0, 123, 0);                          /* all notes off before the mode changes */
            ctl[P_NOTES] = keys ? 1.0f : 0.0f;
        }
        for (t = ceil(t0 / 2500.0) * 2500.0; t < t1; t += 2500.0) {       /* the chord's on */
            uint32_t f = (uint32_t)((t - t0) * fpms);
            midi(f, 0x90, 60, 100); midi(f, 0x90, 64, 90); midi(f, 0x90, 67, 95);
        }
        for (t = ceil((t0 - 2000.0) / 2500.0) * 2500.0 + 2000.0; t < t1; t += 2500.0) {
            uint32_t f = (uint32_t)((t - t0) * fpms);
            if (t >= 0) { midi(f, 0x80, 60, 0); midi(f, 0x80, 64, 0); midi(f, 0x80, 67, 0); }
        }
        for (t = ceil(t0 / 93.75) * 93.75; t < t1; t += 93.75) {
            uint32_t f = (uint32_t)((t - t0) * fpms);
            int k = (int)llround(t / 93.75);
            midi(f, 0x90, run[k % 8], (uint8_t)(70 + 7 * (k % 5)));
        }
        for (t = ceil((t0 - 60.0) / 93.75) * 93.75 + 60.0; t < t1; t += 93.75) {
            uint32_t f = (uint32_t)((t - t0) * fpms);
            int k = (int)llround((t - 60.0) / 93.75);
            if (t >= 60.0) midi(f, 0x80, run[k % 8], 0);
        }
        period();
    }
    midi(0, 0xB0, 123, 0);
    ctl[P_NOTES] = 0.0f;
    period();
}
/* a note every 500 ms (250 ms on) beside the other workloads */
static void beside_notes(long i)
{
    double fpms = rate / 1000.0, t0 = (double)i * period_n / fpms, t1 = t0 + period_n / fpms, t;
    for (t = ceil(t0 / 500.0) * 500.0; t < t1; t += 500.0)
        midi((uint32_t)((t - t0) * fpms), 0x90, (uint8_t)(55 + ((int)(t / 500.0) % 4) * 4), 90);
    for (t = ceil((t0 - 250.0) / 500.0) * 500.0 + 250.0; t < t1; t += 500.0)
        if (t >= 250.0)
            midi((uint32_t)((t - t0) * fpms), 0x80, (uint8_t)(55 + ((int)((t - 250.0) / 500.0) % 4) * 4), 0);
}
static void ph_preset(double s)
{
    static const int pat[] = {3, 7, 1, 12, 5, 20, 0, 9, 15, 2, 24, 6, 11, 4, 18, 8};
    long i, n = periods_of(s), every = periods_of(4.0);
    for (i = 0; i < n; i++) {
        if (i % every == 0)
            choose(core, pat[(i / every) % (long)(sizeof pat / sizeof pat[0])]);
        beside_notes(i);
        period();
    }
    midi(0, 0xB0, 123, 0);
    period();
}
/* K1..K4 in turn (2 s each), a detent every other period (~94 per second), direction flips each second; every 6 s
 * Select and Algorithm three detents there and back (menus, GR!MM's track) */
static void ph_knobs(double s)
{
    long i, n = periods_of(s), two = periods_of(2.0), one = periods_of(1.0), six = periods_of(6.0);
    for (i = 0; i < n; i++) {
        int k = 2 + (int)((i / two) % 4);                   /* P_ENC0 + 2.. = K1..K4 */
        int dir = (i / one) % 2 ? -1 : 1;
        long in6 = i % six;
        if (i % 2 == 0)
            ctl[P_ENC0 + k] = (float)(((int)ctl[P_ENC0 + k] + dir + 128) % 128);
        if (in6 < 12 && in6 % 2 == 0)                       /* Select / Algorithm: +3 then -3, 2 periods apart */
            ctl[P_ENC0 + ((i / six) % 2)] = (float)(((int)ctl[P_ENC0 + ((i / six) % 2)] + (in6 < 6 ? 1 : -1) + 128) % 128);
        beside_notes(i);
        period();
    }
    midi(0, 0xB0, 123, 0);
    period();
}
/* a firmware switch every 6 s, between the core and another (-X), notes beside: the silence each switch leaves
 * (the ring runs dry while the worker closes one and powers on the other) */
static const char *other_core = "choralroot";
static void ph_switch(double s)
{
    long i, n = periods_of(s), every = periods_of(6.0);
    int k = 0, u0 = 0, maxgap = 0, nsw = 0;
    for (i = 0; i < n; i++) {
        if (i % every == 0) {
            if (nsw) {
                int g = fpdbg(2) - u0;
                if (g > maxgap)
                    maxgap = g;
            }
            u0 = fpdbg(2);
            choose(k++ % 2 ? core : other_core, 0);
            nsw++;
        }
        beside_notes(i);
        period();
    }
    if (nsw) {
        int g = fpdbg(2) - u0;
        if (g > maxgap)
            maxgap = g;
    }
    choose(core, 0);
    printf("# switch core=%s other=%s switches=%d max_gap_frames=%d max_gap_ms=%.1f\n", core, other_core, nsw, maxgap,
           maxgap / 44.1);
    midi(0, 0xB0, 123, 0);
    period();
}
static void press(int btn)
{
    ctl[P_BTN0 + btn] = 1.0f;
    period();
    period();
    ctl[P_BTN0 + btn] = 0.0f;
}
static void ph_seq(double s)
{
    long i, n = periods_of(s);
    tp.rolling = 1;
    tp.q = 0;
    tp.changed = 1;
    for (i = 0; i < n; i++) {
        if (i == n / 2)
            press(FM1P_B_PLAY);
        period();
    }
    press(FM1P_B_PLAY);
    tp.rolling = 0;
    tp.changed = 1;
    period();
}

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
    const char *so, *phases = "boot,idle,notes,preset,knobs,seq";
    double secs = 60.0, boot_s = 10.0;
    int fifo = 83, i, opt, low = 0, uri = 0;
    void *dl;
    LV2_Descriptor *(*get)(uint32_t);
    static LV2_URID_Map map = {0, map_cb};
    static LV2_Feature fmap = {LV2_URID__map, &map};
    const LV2_Feature *feats[] = {&fmap, 0};
    char bundle[600], *slash, phase[32];
    const char *p;
    while ((opt = getopt(argc, argv, "p:r:t:b:f:P:LUWX:")) != -1) {
        switch (opt) {
        case 'p': period_n = (uint32_t)atoi(optarg); break;
        case 'r': rate = atof(optarg); break;
        case 't': secs = atof(optarg); break;
        case 'b': boot_s = atof(optarg); break;
        case 'f': fifo = atoi(optarg); break;
        case 'P': phases = optarg; break;
        case 'L': low = 1; break;
        case 'U': uri = 1; break;
        case 'W': watched = 1; break;
        case 'X': other_core = optarg; break;
        default: return 2;
        }
    }
    if (argc - optind < 2) {
        fprintf(stderr, "usage: core_burst fm1player-burst.so <core id> [-p period] [-r rate] [-t phase s] [-b boot s] [-f fifo prio, 0 none] [-P phases]\n");
        return 2;
    }
    so = argv[optind];
    core = argv[optind + 1];
    if (access("/dev/shm", W_OK) && !getenv("FM1_SHM_DIR") && mkdtemp(shm_tmp)) {
        setenv("FM1_SHM_DIR", shm_tmp, 1);
        atexit(shm_dir_cleanup);
    }
    if (!(dl = dlopen(so, RTLD_NOW))) {
        fprintf(stderr, "%s\n", dlerror());
        return 1;
    }
    get = (LV2_Descriptor * (*)(uint32_t)) dlsym(dl, "lv2_descriptor");
    fpdbg = (int (*)(int))dlsym(dl, "fm1player_debug");
    fpburst = (void (*)(fm1burst_t *, int))dlsym(dl, "fm1player_burst");
    if (!get || !fpdbg || !fpburst) {
        fprintf(stderr, "%s: not a burst build (fm1player_burst missing: make burst)\n", so);
        return 1;
    }
    d = get(uri);                                           /* -U: the Felucca URI (its parameter ports, unconnected) */
    snprintf(bundle, sizeof bundle, "%s", so);
    if ((slash = strrchr(bundle, '/')))
        *slash = 0;
    else
        snprintf(bundle, sizeof bundle, ".");
    {
        char pu[32];
        snprintf(pu, sizeof pu, "%.3f", period_n * 1e6 / rate);
        setenv("FM1_BURST_PERIOD_US", pu, 1);                /* (the plugin's per-period stats: this host's period) */
    }
    h = d->instantiate(d, rate, bundle, feats);
    if (!h)
        return 1;
    {   /* the shm file's reader word (-W) */
        char f[300];
        const char *dir = getenv("FM1_SHM_DIR");
        int fd;
        snprintf(f, sizeof f, "%s/fm1player_%d", dir && *dir ? dir : "/dev/shm", (int)getpid());
        if ((fd = open(f, O_RDWR)) >= 0) {
            void *m = mmap(0, 32, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            if (m != MAP_FAILED)
                shm_word = (volatile uint32_t *)((uint8_t *)m + 24);
            close(fd);
        }
    }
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
    L = calloc(period_n, sizeof *L);
    R = calloc(period_n, sizeof *R);
    ctl[P_LEVEL] = 0.7f;
    for (i = 0; i < 6; i++)
        ctl[P_ENC0 + i] = 64.0f;
    ctl[P_PRESETS] = 64.0f;
    ctl[P_CLOCK] = 1.0f;                                    /* Transport, the default */
    ctl[P_LATENCY] = low ? 1.0f : 0.0f;
    d->connect_port(h, 0, &seq);
    d->connect_port(h, 1, L);
    d->connect_port(h, 2, R);
    for (i = 3; i < NPORT; i++)
        d->connect_port(h, (uint32_t)i, &ctl[i]);
    d->activate(h);                                          /* the worker: this thread's scheduling (SCHED_OTHER) */
    {
        struct sched_param sp;
        int pol, e = 0;
        if (fifo > 0) {
            sp.sched_priority = fifo;
            e = pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
        }
        pthread_getschedparam(pthread_self(), &pol, &sp);
        printf("# core=%s uri=%s rate=%.0f period=%u run_thread=%s prio=%d%s worker created before (FM1_WORKER_SCHED=%s) "
               "watched=%d\n", core, uri ? "felucca" : "generic", rate,
               period_n, pol == SCHED_FIFO ? "SCHED_FIFO" : "SCHED_OTHER", sp.sched_priority,
               e ? " (FIFO refused: no RLIMIT_RTPRIO)" : "", getenv("FM1_WORKER_SCHED") ? getenv("FM1_WORKER_SCHED") : "default",
               watched);
        fflush(stdout);
    }
    clock_gettime(CLOCK_MONOTONIC, &next_t);
    p = phases;
    while (*p) {
        size_t l = strcspn(p, ",");
        snprintf(phase, sizeof phase, "%.*s", (int)l, p);
        p += l + (p[l] == ',');
        if (!strcmp(phase, "boot")) {                       /* power-on: the first period chooses the firmware */
            long k, n = periods_of(boot_s + 30.0);
            choose(core, 0);
            phase_begin();
            for (k = 0; k < n && fpdbg(1) < (int)(boot_s * 1000.0); k++)
                period();
            phase_end("boot");
        } else {
            phase_begin();
            if (!strcmp(phase, "idle")) ph_idle(secs);
            else if (!strcmp(phase, "notes")) ph_notes(secs);
            else if (!strcmp(phase, "preset")) ph_preset(secs);
            else if (!strcmp(phase, "knobs")) ph_knobs(secs);
            else if (!strcmp(phase, "seq")) ph_seq(secs);
            else if (!strcmp(phase, "switch")) ph_switch(secs);
            else { fprintf(stderr, "unknown phase %s\n", phase); continue; }
            phase_end(phase);
        }
    }
    d->deactivate(h);
    d->cleanup(h);
    return 0;
}
