/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Ronald Summers and contributors */
/* FM1_BURST_STATS: how far the worker falls behind real time, per firmware (test/core_burst.c reads it). Only in a build
 * with -DFM1_BURST_STATS (make burst: fm1player-burst.so); the plugin as shipped has none of it.
 *
 * The worker's work for one device ms (the commands due, fp_run_ms, the screen publish, the flash check) is timed on the
 * monotonic clock ("wall") and on the thread's CPU clock. From the wall times:
 *   hist          wall time per device ms, BURST_BIN_US bins up to BURST_NBIN (the last bin: that or more)
 *   debt          the backlog of a worker that had to make one device ms per real ms: debt = max(0, debt + wall - 1 ms)
 *                 (Lindley); its maximum is the lead a ring needs to absorb the worst burst (sleeps not counted)
 *   behind_run    the longest run of consecutive device ms with debt > 0
 *   over_run      the longest run of consecutive device ms that each took more than 1 ms
 * The worst ms is kept with its parts (tick, frame/idle, audio blocks, publish) and its CPU time (wall >> cpu: the
 * thread was preempted). run() keeps the lowest ring fill it leaves behind (after its pulls) and the underruns once the
 * ring was first full after a power-on ("primed"; the first fill after a power-on underruns by design). */
#ifndef FM1BURST_H
#define FM1BURST_H
#include <stdint.h>

#define BURST_BIN_US 10u
#define BURST_NBIN 4000u                                 /* 0 .. 40 ms in 10 us bins */

typedef struct {
    uint32_t ar_target;                                  /* the ring's target (frames at 44.1 kHz) in this build / run */
    uint64_t n;                                          /* device ms timed */
    uint64_t n_frame;                                    /* of them with a UI frame() */
    uint32_t hist[BURST_NBIN];
    double sum_us, sum_cpu_us;
    double part_us[5];                                   /* sums: tick, frame, idle, audio blocks, publish */
    double max_us, max_cpu_us, max_part_us[5];           /* the worst ms, its CPU time and its parts */
    uint32_t max_ms;                                     /* its device ms */
    int max_frame;                                       /* it had a frame() */
    double max_frame_part_us, max_idle_part_us, max_publish_us;   /* each part's own worst */
    double debt_us, max_debt_us;
    uint32_t behind, max_behind;                         /* consecutive device ms with debt > 0 */
    uint32_t over, max_over;                             /* consecutive device ms over 1 ms each */
    double max_wake_late_us;                             /* the worker's 1 ms sleep: the latest wake-up after its target */
    double params_sum_us, params_max_us;                 /* fpp_tick (a firmware URI's parameters): read-back and texts */
    double open_us;                                      /* the last power-on (close + open + init) */
    uint32_t boots;
    /* the device ms that fall into one host period (FM1_BURST_PERIOD_US, default 256 frames at 48 kHz): what the core
     * would cost run() if it ran there, inline. Device ms k belongs to period floor(k * 1000 / period_us). */
    double period_us;
    uint64_t np;                                         /* periods counted */
    uint32_t phist_cpu[BURST_NBIN];                      /* the period's thread CPU time */
    uint32_t phist_core[BURST_NBIN];                     /* the period's tick + frame + idle + audio (wall; no publish) */
    double pmax_cpu_us, pmax_core_us, pmax_part_us[5];   /* the worst period (by core time) and its parts */
    uint32_t pmax_nms, pmax_nframe;                      /* its device ms, of them with a frame() */
    double pcur_cpu, pcur_part[5];                       /* (the period being summed) */
    uint32_t pcur_nms, pcur_nframe;
    uint64_t pcur;
    int pcur_valid;
    /* run() (the audio thread) */
    uint32_t min_fill;                                   /* the lowest fill run() left (frames at 44.1 kHz), ~0u: none yet */
    uint32_t min_fill_primed;                            /* the same, counted only while primed */
    uint32_t underruns, underruns_primed;
    uint64_t runs;
    int primed;
} fm1burst_t;

#endif
