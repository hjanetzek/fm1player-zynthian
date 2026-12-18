/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Ronald Summers and contributors */
/* FM1Player: an LV2 instrument that plays FM-1 firmware cores (*.fm1core, the loadable modules of FM1VST,
 * https://github.com/Quixotic7/FM1VST, core-api/fm1core.h: ABI 5 / 6) on Zynthian (Debian trixie, aarch64) or any
 * LV2 host. One plugin, many firmwares: the "Firmware" port picks which core is loaded.
 *
 * It does what FM1VST's engine does (engine/device.cpp), without JUCE: the device clock one millisecond at a time
 * (tick; a UI frame every 15 ms, else idle; the 128-frame audio blocks that have fallen due at 44.1 kHz), all on ONE
 * worker thread, as the core contract requires. Everything the host sends (MIDI, knobs, buttons) goes through a
 * lock-free queue; the audio comes back through a ring (the clock is paced by it, so a slow UI frame is absorbed by
 * the ring and does not become an xrun); each new screen is published to /dev/shm/fm1player_<pid> for the widget; the
 * firmware's flash image (its saved sounds and settings) is kept per core in ~/.fm1player/<id>/flash.bin.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>
#include <time.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sched.h>
#include <stddef.h>
#include <lv2/core/lv2.h>
#include <lv2/atom/atom.h>
#include <lv2/atom/util.h>
#include <lv2/urid/urid.h>
#include <lv2/midi/midi.h>
#include <lv2/time/time.h>
#include <lv2/state/state.h>
#include <lv2/options/options.h>
#include <lv2/buf-size/buf-size.h>
#include "fm1core.h"
#ifdef FM1_BURST_STATS
#include "fm1burst.h"
#endif

#define FP_URI "urn:fm1player:lv2"
#define FP_MAXCORES 64

/* ------------------------------------------------------------------ ports --- */
enum {
    P_MIDI = 0, P_OUT_L, P_OUT_R,
    C_LEVEL,                                            /* the MASTER pot, 0..1 */
    C_NOTES,                                            /* 0: MIDI goes to the firmware's own MIDI input; 1: notes 53..79 are the panel's keys */
    C_ENC0,                                             /* 6 endless knobs, as relative ports: SELECT ALGORITHM K1..K4 (fp_enc_role maps them) */
    C_BTN0 = C_ENC0 + 6,                                /* 14 buttons, a rising edge presses */
    /* the device panel's ports (pprops:notOnGUI: for a panel widget / a controller mapping, not zynthian's pages). In index
     * order, which is the order one run() queues them: the held buttons come before the keys, so "button held, then a key"
     * reaches the firmware in that order even when both change in the same period */
    C_PRESETS = C_BTN0 + FM1P_NB,                        /* the PRESETS knob, relative as the other knobs */
    C_HOLD0,                                            /* 14 momentary buttons: held while 1 */
    C_KEY0 = C_HOLD0 + FM1P_NB,                         /* 27 keys: 0 up, 1..127 held with that velocity */
    C_CLOCK = C_KEY0 + FM1P_NKEY,                       /* the MIDI clock the firmware gets: CLK_* */
    C_LATENCY,                                          /* who runs the core: LAT_SAFE the worker (a ring of 17 / 35 ms at quantum 256, see AR_TARGET), LAT_LOW run() */
    FP_NPORT
};
enum { CLK_OFF, CLK_TRANSPORT, CLK_MIDI };              /* the Clock port: none / made from the host's transport / the MIDI input's */
enum { LAT_SAFE, LAT_LOW };                             /* the Latency port (see "who runs the core") */
#define FP_NCTL (FP_NPORT - C_LEVEL)
/* The firmware and the patch are not ports: a bank/preset (LV2 state) sets them, see fp_state_save/fp_state_restore. */
static const uint8_t fp_enc_role[6] = {FM1P_E_SELECT, FM1P_E_ALGO, FM1P_E_K1, FM1P_E_K2, FM1P_E_K3, FM1P_E_K4};   /* Zynthian shows 4 controls a page: Level, Notes, Select, Algorithm; then the 4 knobs */

/* ---------------------------------------------------- host -> worker queue --- */
/* Each command carries its due time: the device sample (counted as fp_aw counts them, across power-ons) at which it is to
 * reach the firmware. run() gives an event at frame f of its cycle the due time fp_ar + f * ratio + FP_LAT (fp_ar: the
 * device sample run() plays at frame 0), and the worker applies it before the device ms in which that sample falls. So
 * every event reaches the firmware FP_LAT after it was played, to the device ms: the latency is fixed and the jitter at
 * most 1 ms, where before it was a period and the worker's bursts. FP_LAT is the most the worker can run ahead of fp_ar
 * (AR_TARGET, plus the 128-frame block and the ms that can follow it) plus a margin: an event is never due before the
 * worker has run past it. */
typedef struct { uint8_t kind; uint8_t a; int32_t v; uint32_t due; } fp_cmd_t;
enum { K_MIDI, K_ENC, K_BTN, K_MASTER, K_KEY, K_ALLOFF, K_HOLD, K_KEYP, K_PRESET, K_PARAM };
#define CQ 1024u
#define FP_STEP_MS 30u                                   /* device ms between track steps, and the default for a firmware not listed in fp_start */
static fp_cmd_t fp_q[CQ];
static uint32_t fp_qw, fp_qr;                            /* single producer (audio), single consumer (worker) */
static uint32_t fp_due;                                  /* the due time fp_push gives (set by run() per event) */
static void fp_push(uint8_t kind, uint8_t a, int32_t v)
{
    uint32_t w = __atomic_load_n(&fp_qw, __ATOMIC_RELAXED), r = __atomic_load_n(&fp_qr, __ATOMIC_ACQUIRE);
    if (w - r >= CQ)
        return;                                          /* full: drop (never block the audio thread) */
    fp_q[w % CQ].kind = kind;
    fp_q[w % CQ].a = a;
    fp_q[w % CQ].v = v;
    fp_q[w % CQ].due = fp_due;
    __atomic_store_n(&fp_qw, w + 1u, __ATOMIC_RELEASE);
}

/* ------------------------------------------------------------- audio ring --- */
#define AR 16384u                                        /* the ring's capacity: a power of two (the indices wrap) */
/* Frames kept ahead (AR_TARGET): the firmware's base plus the host period's excess over the Duet's.
 * The base is per firmware (fp_ring, set by the worker at each power-on), from the burst measurements on the Duet at
 * quantum 256 / 48 kHz (results 2026-12-13 / -14): the worst drawdown under load x 1.5. That drawdown was one period
 * (run() takes a period at once) plus the worker's wake-up latency and bursts, which are wall time, not periods. So a
 * larger period needs the base plus what the period has over the Duet's 256 frames (FP_DUET_P device frames), to keep
 * the same margin for the worker: at quantum 1024 / 48 kHz 768 + 705 = 1473 frames (33.4 ms).
 * The period (fp_period, device frames): the host's buf-size options at instantiate (nominalBlockLength, else a
 * maxBlockLength of at most FP_OPT_MAXP), and the largest n run() was called with, which grows it at once (PipeWire's
 * quantum can change at runtime, hosts may give no options). It shrinks at the next power-on, to the last period seen. */
#define AR_TARGET_DEF 768u                               /* 17.4 ms: FP_LAT 26.3 ms (at the Duet's period) */
#define FP_DUET_P 236u                                   /* the Duet's period the table was measured at: 256 frames at 48 kHz */
#define FP_OPT_MAXP 2048u                                /* a maxBlockLength above this is a bound, not the period: ignored */
#define AR_TARGET_MAX (AR - 4u * FM1P_BLOCK)
static uint32_t fp_ar_base = AR_TARGET_DEF;              /* (atomic) the firmware's, at the Duet's period */
static uint32_t fp_period = FP_DUET_P;                   /* (atomic; run() writes it, instantiate sets it) */
static uint32_t fp_period_opt;                           /* the period the options gave (device frames, 0: none) */
static int fp_period_reset;                              /* (atomic) power-on: run() sets fp_period to its own next */
static uint32_t fp_ar_target_of(uint32_t base, uint32_t period)
{
    uint32_t t = base + (period > FP_DUET_P ? period - FP_DUET_P : 0u);
    return t < AR_TARGET_MAX ? t : AR_TARGET_MAX;
}
#define AR_TARGET fp_ar_target_of(__atomic_load_n(&fp_ar_base, __ATOMIC_RELAXED), __atomic_load_n(&fp_period, __ATOMIC_RELAXED))
#ifdef FM1_BURST_STATS
static uint32_t fp_ar_force;                             /* (the measuring build: $FM1_AR_TARGET, frames, for every core) */
#endif
#define FP_LAT (AR_TARGET + 2u * FM1P_BLOCK + 3u * 45u)    /* device samples from an event to the firmware (26.3 ms at 768,
                                                          * 42.3 ms at quantum 1024 / 48 kHz) */
static volatile uint32_t fp_late;                        /* commands that reached the firmware after their device ms (the test) */
static float fp_ar_l[AR], fp_ar_r[AR];
static uint32_t fp_aw, fp_ar;                            /* worker writes, audio reads */
static volatile uint32_t fp_underruns;
static volatile int fp_stop;
static pthread_t fp_thr;
static int fp_run_flag, fp_instances;
static volatile int fp_preset_want;                      /* the patch's number = steps from power-on (set by the preset state) */
static volatile int fp_want = -1;                        /* the firmware: index into the sorted list of *.fm1core files (set by the preset state), -1: not yet */

#ifdef FM1_BURST_STATS
/* (fm1burst.h) the worker's fields are reset by the worker itself when fp_bs_reset is set; run()'s by the caller of
 * fm1player_burst, which is run()'s thread */
static fm1burst_t fp_bs;
static volatile int fp_bs_reset;
static double fp_bs_now(clockid_t k)
{
    struct timespec t;
    clock_gettime(k, &t);
    return (double)t.tv_sec * 1e6 + (double)t.tv_nsec * 1e-3;
}
#define BS_NOW() fp_bs_now(CLOCK_MONOTONIC)
static void fp_bs_worker_reset(void)
{
    fp_bs.n = fp_bs.n_frame = 0;
    memset(fp_bs.hist, 0, sizeof fp_bs.hist);
    fp_bs.sum_us = fp_bs.sum_cpu_us = 0;
    memset(fp_bs.part_us, 0, sizeof fp_bs.part_us);
    fp_bs.np = 0;
    memset(fp_bs.phist_cpu, 0, sizeof fp_bs.phist_cpu);
    memset(fp_bs.phist_core, 0, sizeof fp_bs.phist_core);
    fp_bs.pmax_cpu_us = fp_bs.pmax_core_us = 0;
    memset(fp_bs.pmax_part_us, 0, sizeof fp_bs.pmax_part_us);
    fp_bs.pmax_nms = fp_bs.pmax_nframe = 0;
    fp_bs.pcur_valid = 0;
    fp_bs.max_us = fp_bs.max_cpu_us = 0;
    memset(fp_bs.max_part_us, 0, sizeof fp_bs.max_part_us);
    fp_bs.max_ms = 0;
    fp_bs.max_frame = 0;
    fp_bs.max_frame_part_us = fp_bs.max_idle_part_us = fp_bs.max_publish_us = 0;
    fp_bs.debt_us = fp_bs.max_debt_us = 0;
    fp_bs.behind = fp_bs.max_behind = fp_bs.over = fp_bs.max_over = 0;
    fp_bs.max_wake_late_us = 0;
    fp_bs.params_sum_us = fp_bs.params_max_us = 0;
}
static double fp_bs_part[5];                             /* this ms: tick, frame, idle, audio, publish */
/* the device ms `ms` (its CPU time and parts) into its host period; a period is counted when the next one begins */
static void fp_bs_period(uint32_t ms, double cpu, int frame)
{
    uint64_t g = (uint64_t)((double)ms * 1000.0 / fp_bs.period_us);
    int k;
    if (fp_bs.pcur_valid && g != fp_bs.pcur) {
        double core = fp_bs.pcur_part[0] + fp_bs.pcur_part[1] + fp_bs.pcur_part[2] + fp_bs.pcur_part[3];
        uint32_t bc = (uint32_t)(fp_bs.pcur_cpu / BURST_BIN_US), bk = (uint32_t)(core / BURST_BIN_US);
        fp_bs.phist_cpu[bc < BURST_NBIN ? bc : BURST_NBIN - 1u]++;
        fp_bs.phist_core[bk < BURST_NBIN ? bk : BURST_NBIN - 1u]++;
        fp_bs.np++;
        if (fp_bs.pcur_cpu > fp_bs.pmax_cpu_us)
            fp_bs.pmax_cpu_us = fp_bs.pcur_cpu;
        if (core > fp_bs.pmax_core_us) {
            fp_bs.pmax_core_us = core;
            memcpy(fp_bs.pmax_part_us, fp_bs.pcur_part, sizeof fp_bs.pcur_part);
            fp_bs.pmax_nms = fp_bs.pcur_nms;
            fp_bs.pmax_nframe = fp_bs.pcur_nframe;
        }
    }
    if (!fp_bs.pcur_valid || g != fp_bs.pcur) {
        fp_bs.pcur = g;
        fp_bs.pcur_valid = 1;
        fp_bs.pcur_cpu = 0;
        memset(fp_bs.pcur_part, 0, sizeof fp_bs.pcur_part);
        fp_bs.pcur_nms = fp_bs.pcur_nframe = 0;
    }
    fp_bs.pcur_cpu += cpu;
    for (k = 0; k < 5; k++)
        fp_bs.pcur_part[k] += fp_bs_part[k];
    fp_bs.pcur_nms++;
    fp_bs.pcur_nframe += (uint32_t)frame;
}
static int fp_bs_frame;
#define BS_PART(i, t0) (fp_bs_part[i] += BS_NOW() - (t0))
#else
#define BS_NOW() 0.0
#define BS_PART(i, t0) ((void)(t0))
#endif

/* ------------------------------------------------------------ core list --- */
static char fp_cores_dir[600];
static char fp_core_file[FP_MAXCORES][700];
static char fp_core_id[FP_MAXCORES][64];
static int fp_ncores;
static volatile int fp_loaded = -1;                      /* index of the core running (worker), for the debug hook */
static volatile int fp_booted;
static volatile uint32_t fp_dev_ms;

static int fp_cmp(const void *a, const void *b) { return strcmp((const char *)a, (const char *)b); }
static void fp_scan(const char *bundle)
{
    const char *env = getenv("FM1_CORES"), *home = getenv("HOME");
    char cand[3][600];
    char names[FP_MAXCORES][64];
    int i, n = 0;
    snprintf(cand[0], sizeof cand[0], "%s", env && *env ? env : "");
    snprintf(cand[1], sizeof cand[1], "%s/cores", bundle ? bundle : ".");
    snprintf(cand[2], sizeof cand[2], "%s/.fm1player/cores", home && *home ? home : "/tmp");
    fp_ncores = 0;
    fp_cores_dir[0] = 0;
    for (i = 0; i < 3 && !fp_ncores; i++) {              /* the first directory that holds any core */
        DIR *d;
        struct dirent *e;
        if (!cand[i][0] || !(d = opendir(cand[i])))
            continue;
        n = 0;
        while ((e = readdir(d)) && n < FP_MAXCORES) {
            size_t l = strlen(e->d_name), s = strlen(FM1CORE_SUFFIX);
            if (l > s && l - s < 64 && !strcmp(e->d_name + l - s, FM1CORE_SUFFIX)) {
                memcpy(names[n], e->d_name, l - s);
                names[n][l - s] = 0;
                n++;
            }
        }
        closedir(d);
        if (n) {
            qsort(names, (size_t)n, sizeof names[0], fp_cmp);
            snprintf(fp_cores_dir, sizeof fp_cores_dir, "%s", cand[i]);
            for (int k = 0; k < n; k++) {
                snprintf(fp_core_id[k], sizeof fp_core_id[k], "%s", names[k]);
                snprintf(fp_core_file[k], sizeof fp_core_file[k], "%s/%s%s", fp_cores_dir, names[k], FM1CORE_SUFFIX);
            }
            fp_ncores = n;
        }
    }
}

/* -------------------------------------------------------- shared-memory screen --- */
#define SHM_MAGIC 0x31504D46u                            /* "FMP1" little endian */
#define SHM_HDR 32u
/* header word 6 (offset 24): a reader that shows the screen bumps it (any value change, at least every second). The
 * screen is converted into the shm at the publish rate (16 ms) while it moved within the last FP_READER_MS, else at
 * most once a second: nobody looks, and the RGB conversion is most of the publish's cost. A reader that can't write
 * (another user: the file is 0644) still gets a frame a second. */
#define SHM_READER_OFF 24u
#define FP_READER_MS 2000u
#define SHM_PIX (240u * 240u * 3u)
/* The panel block (after the pixels; header word 5 bit 0 says it is there, so a reader of the pixels only keeps working):
 * the LEDs, what the firmware sees held, the knobs' turns, the firmware's labels. Written inside the same seq window as the
 * pixels. Layout (little endian), version 1:
 *     0  u32 magic "FMPB"     4 u32 version (1)     8 u32 size of the block (512)
 *    12  u8  led_key[27]      each note key's LED, 0..255 (FM1P_LED_*)
 *    39  u8  led_btn[14]      each button's LED, FM1P_B_* order
 *    53  u8  led_play_green
 *    54  u8  flags            bit 0 a firmware is running, bit 1 it halted (the plugin powers it on again), bit 2 Notes as keys
 *    55  u8  (0)
 *    56  u32 keys_held        bit k: key k held (ports, MIDI as keys)
 *    60  u32 buttons_held     bit b: button b held (FM1P_B_* order; ports and taps)
 *    64  i32 enc_turns[7]     detents given to each knob since its power-on (FM1P_E_* order: SELECT ALGO PRESETS K1..K4)
 *    92  i32 master           the MASTER pot, 0..1023
 *    96  u32 label_epoch      moves when a name or caption below changed
 *   100  char firmware_id[32], firmware_name[32]
 *   164  char button_names[14][12]   the firmware's own labels, FM1P_B_* order
 *   332  char knob_caption[8][20]    what each knob (FM1P_E_* order, MASTER last) controls on this screen: the parameter's name,
 *                                    "" for a navigation knob
 *   492  u32 boots            counts power-ons (a firmware switch or a reboot): a reader lets go of what it latched
 *   496  (zeros up to 512) */
#define SHM_PB_OFF (SHM_HDR + SHM_PIX)
#define SHM_PB_SIZE 512u
#define SHM_PB_MAGIC 0x42504D46u                         /* "FMPB" little endian */
/* then the params block (header word 5 bit 1; a URI with firmware parameters: fm1params.h) */
#define SHM_PP_SIZE 16384u
#define SHM_SIZE (SHM_PB_OFF + SHM_PB_SIZE + SHM_PP_SIZE)
static uint8_t fpp_blk[SHM_PP_SIZE];                     /* the params block (fm1params.h): clock thread */
static uint32_t fpp_gen;                                 /* moves with every change to fpp_blk */
static int fpp_n;                                        /* the firmware parameters' slots (fm1params.h), 0: none */
static uint8_t *fp_shm;
static char fp_shm_path[256];
static volatile int fp_notes_on;                         /* Notes as keys (for the panel block's flags) */
static uint32_t fp_boots;
static volatile uint32_t fp_ready_boots;                 /* fp_boots once the firmware is up (its boot_ms passed): the clock
                                                          * tells a firmware that just came up where the transport is */

static void fp_shm_open(void)
{
    int fd;
    /* FM1_SHM_DIR: another directory than /dev/shm (sandboxed builds' tests, where /dev/shm isn't writable) */
    const char *dir = getenv("FM1_SHM_DIR");
    snprintf(fp_shm_path, sizeof fp_shm_path, "%s/fm1player_%d", dir && *dir ? dir : "/dev/shm", (int)getpid());
    fd = open(fp_shm_path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        fprintf(stderr, "fm1player: can't publish the screen to %s: %s\n", fp_shm_path, strerror(errno));
        return;
    }
    if (ftruncate(fd, SHM_SIZE) == 0) {
        void *m = mmap(0, SHM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (m != MAP_FAILED) {
            uint32_t *h = (uint32_t *)m;
            memset(m, 0, SHM_SIZE);
            h[0] = SHM_MAGIC;
            h[1] = 1;
            ((uint16_t *)m)[6] = 240;
            ((uint16_t *)m)[7] = 240;
            h[4] = 1;                                    /* format 1 = RGB888 */
            h[5] = fpp_n ? 3 : 1;                        /* features: bit 0 the panel block, bit 1 the params block */
            h = (uint32_t *)((uint8_t *)m + SHM_PB_OFF);
            h[0] = SHM_PB_MAGIC;
            h[1] = 1;
            h[2] = SHM_PB_SIZE;
            fp_shm = (uint8_t *)m;
        }
    }
    close(fd);
}

typedef struct {                                         /* the panel block's contents after its 12-byte head */
    uint8_t led_key[FM1P_NKEY], led_btn[FM1P_NB], led_play_green, flags, pad;
    uint32_t keys_held, buttons_held;
    int32_t enc_turns[FM1P_NE - 1], master;
    uint32_t label_epoch;
    char firmware_id[32], firmware_name[32], button_names[FM1P_NB][12], knob_caption[FM1P_NE][20];
    uint32_t boots;
} fp_panel_t;
_Static_assert(sizeof(fp_panel_t) + 12u == 496u, "the panel block's layout");
_Static_assert(offsetof(fp_panel_t, label_epoch) + 12u == 96u && offsetof(fp_panel_t, knob_caption) + 12u == 332u,
               "the panel block's layout");

/* rows: the screen's rows to convert (1 each), NULL all of them; pp NULL: the params block stays as it is */
static void fp_publish_raw(const uint16_t *lcd, const uint8_t *rows, const fp_panel_t *pb, const uint8_t *pp)
{
    uint32_t seq, i, y;
    uint8_t *o;
    volatile uint32_t *sq;
    if (!fp_shm)
        return;
    sq = (volatile uint32_t *)(fp_shm + 8);
    seq = *sq;
    __atomic_store_n(sq, seq | 1u, __ATOMIC_RELEASE);    /* odd: writing */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    memcpy(fp_shm + SHM_PB_OFF + 12u, pb, sizeof *pb);
    if (fpp_n && pp)
        memcpy(fp_shm + SHM_PB_OFF + SHM_PB_SIZE, pp, SHM_PP_SIZE);
    for (y = 0; y < 240u; y++) {
        if (rows && !rows[y])
            continue;
        o = fp_shm + SHM_HDR + y * 240u * 3u;
        for (i = y * 240u; i < (y + 1u) * 240u; i++) {
            uint16_t p = (uint16_t)((lcd[i] >> 8) | (lcd[i] << 8));     /* RGB565 as sent: big-endian */
            uint32_t r = (p >> 11) & 31u, g = (p >> 5) & 63u, b = p & 31u;
            *o++ = (uint8_t)((r << 3) | (r >> 2));
            *o++ = (uint8_t)((g << 2) | (g >> 4));
            *o++ = (uint8_t)((b << 3) | (b >> 2));
        }
    }
    __atomic_store_n(sq, (seq | 1u) + 1u, __ATOMIC_RELEASE);
}

static int fp_pub_all = 1;
static const uint8_t fp_no_rows[240];                                /* the shm's screen is not fp_publish's copy: all rows */
/* (no firmware running: a black screen and a block that says so, at once, so a reader drops its latches) */
static void fp_publish_off(void)
{
    static uint16_t black[240 * 240];
    fp_panel_t pb;
    memset(&pb, 0, sizeof pb);
    pb.boots = fp_boots;
    pb.flags = (uint8_t)(fp_notes_on ? 4u : 0u);
    fp_publish_raw(black, 0, &pb, 0);
    fp_pub_all = 1;
}

/* someone shows the screen: the header's reader word moved within FP_READER_MS (real time; worker) */
static int fp_watched(void)
{
    static uint32_t seen;
    static struct timespec at;
    struct timespec t;
    uint32_t v;
    if (!fp_shm)
        return 0;
    v = __atomic_load_n((const uint32_t *)(fp_shm + SHM_READER_OFF), __ATOMIC_RELAXED);
    clock_gettime(CLOCK_MONOTONIC, &t);
    if (v != seen) {
        seen = v;
        at = t;
        return 1;
    }
    return v && (uint64_t)(t.tv_sec - at.tv_sec) * 1000u + (uint64_t)((t.tv_nsec - at.tv_nsec) / 1000000L) < FP_READER_MS;
}
/* (rows of 240 pixels: differ? A plain loop the compiler vectorises: musl's memcmp is a byte loop) */
static int fp_row_differs(const uint16_t *a, const uint16_t *b)
{
    uint32_t i, d = 0;
    for (i = 0; i < 240u; i++)
        d |= (uint32_t)(a[i] ^ b[i]);
    return d != 0;
}
/* The screen, the panel block and the params block into the shm, when any changed (and a heartbeat each second of
 * device time). lcd_writes: the panel's count (fm1core.h: bumped by every change to lcd), so an unchanged screen costs
 * nothing; a changed one is compared row by row and only the changed rows are converted, and only while someone looks
 * (fp_watched), else once a second. pp: the params block (fpp_blk, or Low's staged copy), pp_gen its generation. */
static void fp_publish(const uint16_t *lcd, uint32_t lcd_writes, const fp_panel_t *pb, const uint8_t *pp, uint32_t pp_gen,
                       uint32_t now_ms, int force)
{
    static uint16_t prev[240 * 240];
    static fp_panel_t prev_pb;
    static uint32_t last_ms, pix_ms, prev_writes, prev_pp_gen;
    static int have_pp;
    uint8_t rows[240];
    uint32_t y, nrows = 0;
    int pix, pb_ch, pp_ch, watched;
    if (!fp_shm)
        return;
    watched = fp_watched();                              /* (every time: it notices the word's moves as they come) */
    pb_ch = memcmp(&prev_pb, pb, sizeof prev_pb) != 0;
    pp_ch = fpp_n && pp && (!have_pp || pp_gen != prev_pp_gen);
    /* the pixels: when the count moved and someone looks; at least once a second (nobody looks, a reader that can't
     * say so, a glue that forgot to count); after fp_publish_off */
    pix = force || fp_pub_all || now_ms - pix_ms >= 1000u || (lcd_writes != prev_writes && watched);
    if (pix) {
        const int all = fp_pub_all || force;
        for (y = 0; y < 240u; y++) {
            rows[y] = (uint8_t)(all || fp_row_differs(prev + y * 240u, lcd + y * 240u));
            if (rows[y]) {
                memcpy(prev + y * 240u, lcd + y * 240u, 240u * sizeof *prev);
                nrows++;
            }
        }
        prev_writes = lcd_writes;
        pix_ms = now_ms;
    }
    if (!force && !nrows && !pb_ch && !pp_ch && now_ms - last_ms < 1000u)
        return;                                          /* unchanged */
    prev_pb = *pb;
    last_ms = now_ms;
    if (pp_ch) {
        prev_pp_gen = pp_gen;
        have_pp = 1;
    }
    fp_publish_raw(prev, nrows ? rows : fp_no_rows, pb, pp_ch || force ? pp : 0);
    fp_pub_all = 0;
}

/* ---------------------------------------------------------------- the flash --- */
static void fp_flash_path(const char *id, char *out, size_t n)
{
    const char *d = getenv("FM1_DATA"), *h = getenv("HOME");
    char dir[480];
    if (d && *d)
        snprintf(dir, sizeof dir, "%s", d);
    else
        snprintf(dir, sizeof dir, "%s/.fm1player", h && *h ? h : "/tmp");
    mkdir(dir, 0755);
    snprintf(out, n, "%s/%s", dir, id);
    mkdir(out, 0755);
    snprintf(out + strlen(out), n - strlen(out), "/flash.bin");
}
static void fp_flash_save(const fm1core_t *c, const char *path)
{
    char tmp[800];
    FILE *f;
    uint8_t *fl = c->flash ? c->flash() : 0;
    if (!fl)
        return;
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    f = fopen(tmp, "wb");
    if (!f)
        return;
    if (fwrite(fl, 1, c->flash_size, f) == c->flash_size && fclose(f) == 0)
        rename(tmp, path);
    else
        unlink(tmp);
}

/* ------------------------------------------------------------------ worker --- */
typedef struct {
    void *dl;
    const fm1core_t *c;
    char flash_path[800];
    uint32_t ms, last_frame;                             /* the device clock (Device::run_ms) */
    uint32_t base;                                       /* the device sample (fp_aw's count) of ms 0: due times -> ms */
    uint64_t frames_done;
    uint32_t keys_midi, keys_port;                       /* panel keys held through MIDI (Notes as keys) / the key ports */
    uint32_t btn_held, btn_release[FM1P_NB];             /* buttons (FM1P_B_* bits) held by a tap port, until btn_release */
    uint32_t btn_port;                                   /* buttons held through the hold ports */
    int32_t turns[FM1P_NE - 1];                          /* detents given per knob role since power-on (the panel block) */
    uint32_t epoch_seen;                                 /* the core's param_epoch() the captions were read at */
    int have_epoch;
    char caption[FM1P_NE][20];                           /* each knob's parameter name on this screen */
    uint32_t label_epoch;
    uint32_t saved_dirty;
    int32_t preset_at;                                   /* the Presets knob steps already given since this power-on */
    uint32_t preset_next;                                /* device ms of the next step */
    int keeps_patch;                                     /* this firmware's flash remembers the patch it was left on */
    int tracks, track;                                   /* tracks the Algorithm knob selects (GR!MM: 4), and the selected one */
    int32_t pos[8];                                      /* each track's own Presets index (preset_at is the selected one's) */
    int32_t track_pending;                               /* Algorithm detents still to give, 30 ms apart */
    uint32_t track_next;
    uint32_t step_ms;                                    /* device ms between Presets steps for this firmware */
    uint32_t quiet_ms;                                   /* device ms to wait after a move is done before the next one (0: none) */
    uint32_t boot_ms;                                    /* device ms after power-on before the first Presets step */
    int32_t hold;                                        /* after a track change: the Presets value to leave alone until it changes (-1: none) */
} fp_dev_t;

#define FP_BOOT_MS 3500u                                 /* Presets steps sent while the firmware boots are lost: start after this */

/* Where each firmware's Presets list stands at power-on, and whether its flash remembers the patch it was left on (both
 * measured). The plugin counts the patch as the index it has stepped the Presets knob to. START is the index of the factory
 * patch the firmware powers on with (CoralFlower: patch 005 = index 4; ChoralRoot: position 1). KEEPS: the flash keeps the
 * patch it was left on, so the plugin saves its index next to the flash (flash.bin.pos) and starts from that when a flash
 * exists. TRACKS: GR!MM has four tracks, selected with the Algorithm knob (T1..T4, no wrap), and the Presets knob loads into
 * the selected one, each with its own position; the plugin follows the track and keeps a position for each. The other
 * firmwares are not measured: index 0 is assumed. */
static const struct { const char *id; int start; int keeps; int tracks; uint32_t step_ms; uint32_t quiet_ms; uint32_t boot_ms; } fp_start[] = {
    {"fmini", 0, 1, 0, 6, 0, 3500},          {"felucca", 0, 1, 0, 6, 0, 1500},       {"coralflower", 4, 1, 0, 6, 0, 1000},
    {"choralroot", 1, 0, 0, 6, 0, 3500},     {"grimm", 0, 0, 4, 6, 0, 2500},         {"mutabledreams", 0, 0, 0, 2, 0, 1000},
    {"zen1", 0, 0, 0, 70, 1200, 1000},       {"vector37", 0, 0, 0, 6, 0, 2000},      {"echofield", 0, 0, 0, 12, 0, 1000}};
/* How fast a firmware takes the Presets steps, measured on each core (a move forward and back, up to the longest list, matched
 * a 30 ms reference): every firmware takes a step per ms except Echofield (6 ms; 5 drops steps) and ZEN-1 (60 ms; it also drops
 * any step that comes 450..950 ms after the last, its scene crossfade, so a finished move is followed by a quiet_ms pause).
 * step_ms is 2 to 3 times the measured limit. boot_ms is the shortest power-on wait that still counted every step (FMini 3000,
 * GR!MM 1500, Vector37 1000, Felucca 500, the rest any), plus about 500 ms. */
/* The ring per firmware where the default is not enough (frames at 44.1 kHz): ZEN-1's scene redraw takes 10-21 ms in
 * one frame() at a preset change */
static const struct { const char *id; uint32_t ring; } fp_ring[] = {{"zen1", 1536u}};
static uint32_t fp_ring_of(const char *id)
{
    unsigned i;
#ifdef FM1_BURST_STATS
    if (fp_ar_force)
        return fp_ar_force;
#endif
    for (i = 0; i < sizeof fp_ring / sizeof fp_ring[0]; i++)
        if (!strcmp(id, fp_ring[i].id))
            return fp_ring[i].ring;
    return AR_TARGET_DEF;
}
static int fp_core_info(const char *id, int *start, int *tracks, uint32_t *step_ms, uint32_t *quiet_ms, uint32_t *boot_ms)
{
    unsigned i;
    *step_ms = FP_STEP_MS;
    *quiet_ms = 0;
    *boot_ms = FP_BOOT_MS;
    for (i = 0; i < sizeof fp_start / sizeof fp_start[0]; i++)
        if (!strcmp(id, fp_start[i].id)) {
            *start = fp_start[i].start;
            *tracks = fp_start[i].tracks;
            *step_ms = fp_start[i].step_ms;
            *quiet_ms = fp_start[i].quiet_ms;
            *boot_ms = fp_start[i].boot_ms;
            return fp_start[i].keeps;
        }
    return 0;
}
static void fp_pos_path(const fp_dev_t *d, char *out, size_t n) { snprintf(out, n, "%s.pos", d->flash_path); }
static void fp_pos_save(const fp_dev_t *d)
{
    char p[900];
    FILE *f;
    if (!d->keeps_patch)
        return;
    fp_pos_path(d, p, sizeof p);
    if ((f = fopen(p, "w"))) {
        fprintf(f, "%d\n", (int)d->preset_at);
        fclose(f);
    }
}

static int fp_master = 716;                              /* the last Level, re-applied to each core as it boots */

static void fp_dev_close(fp_dev_t *d)
{
    if (d->c) {
        if (d->c->flash_sync)
            d->c->flash_sync();
        if (d->c->shutdown)
            d->c->shutdown();                            /* (the flash as the emulator's exit would leave it) */
        if (d->c->flash_dirty && d->c->flash_dirty() != d->saved_dirty) {
            fp_flash_save(d->c, d->flash_path);
            fp_pos_save(d);
        }
    }
    if (d->dl)
        dlclose(d->dl);
    memset(d, 0, sizeof *d);
    fp_loaded = -1;
}

static int fp_dev_open(fp_dev_t *d, int idx)
{
    fm1core_get_fn get;
    FILE *f;
    memset(d, 0, sizeof *d);
    if (idx < 0 || idx >= fp_ncores)
        return 0;
    d->dl = dlopen(fp_core_file[idx], RTLD_NOW | RTLD_LOCAL);
    if (!d->dl) {
        fprintf(stderr, "fm1player: %s\n", dlerror());
        return 0;
    }
    get = (fm1core_get_fn)dlsym(d->dl, FM1CORE_SYMBOL);
    d->c = get ? get(FM1CORE_ABI) : 0;
    if (!d->c && get)
        d->c = get(FM1CORE_ABI_MIN);                     /* (a core of the older ABI: the descriptor's prefix) */
    if (!d->c || d->c->abi_version < FM1CORE_ABI_MIN || d->c->abi_version > FM1CORE_ABI) {
        fprintf(stderr, "fm1player: %s: not an FM-1 core of ABI %u..%u\n", fp_core_file[idx], FM1CORE_ABI_MIN, FM1CORE_ABI);
        dlclose(d->dl);
        memset(d, 0, sizeof *d);
        return 0;
    }
    fp_flash_path(fp_core_id[idx], d->flash_path, sizeof d->flash_path);
    __atomic_store_n(&fp_ar_base, fp_ring_of(fp_core_id[idx]), __ATOMIC_RELAXED);
    __atomic_store_n(&fp_period_reset, 1, __ATOMIC_RELEASE);   /* (a smaller period than the largest: from now on) */
    d->keeps_patch = fp_core_info(fp_core_id[idx], &d->preset_at, &d->tracks, &d->step_ms, &d->quiet_ms, &d->boot_ms);
    d->hold = -1;
    d->preset_next = d->boot_ms;
    f = fopen(d->flash_path, "rb");                      /* stage the saved flash (none: a fresh, erased one) */
    if (f && d->keeps_patch) {                           /* the patch the flash will come up on */
        char p[900];
        FILE *pf;
        fp_pos_path(d, p, sizeof p);
        if ((pf = fopen(p, "r"))) {
            int v;
            if (fscanf(pf, "%d", &v) == 1 && v >= 0 && v < 1000)
                d->preset_at = v;
            fclose(pf);
        }
    }
    {
        uint8_t *buf = f ? (uint8_t *)malloc(d->c->flash_size) : 0;
        size_t n = f && buf ? fread(buf, 1, d->c->flash_size, f) : 0;
        if (f)
            fclose(f);
        d->c->flash_stage(buf, (uint32_t)n);
        free(buf);
    }
    d->c->options(FM1CORE_FLASH_STAGED, 0, 0, 1);
    if (d->c->boot_options)
        d->c->boot_options(-1, 0, -1);
    d->c->panel->ready = 2;                              /* simulated time, before init */
    d->c->panel->master = fp_master;
    d->c->init(0);
    d->base = __atomic_load_n(&fp_aw, __ATOMIC_RELAXED);
    d->saved_dirty = d->c->flash_dirty ? d->c->flash_dirty() : 0;
    fp_loaded = idx;
    return 1;
}

static uint32_t fp_btn_matrix(const fm1panel_t *p, uint32_t labels)   /* FM1P_B_* bits -> matrix bits */
{
    uint32_t m = 0, i;
    for (i = 0; i < FM1P_NB; i++)
        if (labels >> i & 1u)
            m |= 1u << p->btn_id[i];
    return m;
}
/* the panel's held keys and buttons: the OR of their sources. A newly held one is also a tap (FM1VST Device::keys / buttons),
 * so a press and release between two device ms still reaches the firmware. */
static void fp_apply_keys(fp_dev_t *d)
{
    fm1panel_t *p = d->c->panel;
    uint32_t k = d->keys_midi | d->keys_port;
    p->keys_tap |= k & ~p->keys;
    p->keys = k;
}
static void fp_apply_buttons(fp_dev_t *d)
{
    fm1panel_t *p = d->c->panel;
    uint32_t b = fp_btn_matrix(p, d->btn_held | d->btn_port);
    p->buttons_tap |= b & ~p->buttons;
    p->buttons = b;
}

#include "fm1params.h"                                  /* the firmware parameters' ports (FP_URI_FELUCCA) */

static void fp_do(fp_dev_t *d, const fp_cmd_t *c)
{
    fm1panel_t *p = d->c->panel;
    switch (c->kind) {
    case K_MIDI:
        d->c->midi_in((uint32_t)c->v);
        break;
    case K_ENC:
        if (d->tracks > 1 && c->a == FM1P_E_ALGO)
            d->track_pending += c->v;                    /* (given 30 ms apart in fp_run_ms, which follows the track) */
        else if (c->a < FM1P_NE - 1) {
            p->enc[p->enc_id[c->a]] += c->v * p->enc_dir[c->a];
            d->turns[c->a] += c->v;
        }
        break;
    case K_PRESET:                                       /* the PRESETS knob turned by hand: the patch count follows it */
        p->enc[p->enc_id[FM1P_E_PRESETS]] += c->v * p->enc_dir[FM1P_E_PRESETS];
        d->turns[FM1P_E_PRESETS] += c->v;
        if (d->hold < 0) {
            int32_t w = fp_preset_want + c->v;
            d->preset_at += c->v;
            if (d->preset_at < 0)
                d->preset_at = 0;
            fp_preset_want = w < 0 ? 0 : w;              /* (a host's state save keeps the patch reached this way) */
        }
        break;
    case K_BTN:
        if (c->a < FM1P_NB) {
            d->btn_held |= 1u << c->a;
            d->btn_release[c->a] = d->ms + 60u;
            fp_apply_buttons(d);
        }
        break;
    case K_HOLD:                                         /* a = button (FM1P_B_*), v: 1 held, 0 released */
        if (c->a < FM1P_NB) {
            if (c->v)
                d->btn_port |= 1u << c->a;
            else
                d->btn_port &= ~(1u << c->a);
            fp_apply_buttons(d);
        }
        break;
    case K_MASTER:
        fp_master = c->v;
        p->master = c->v;
        break;
    case K_KEY:                                          /* MIDI as keys: a = key 0..26, v: 0 off, 1..127 velocity */
    case K_KEYP:                                         /* a key port: the same */
        if (c->a < FM1P_NKEY) {
            uint32_t bit = 1u << c->a, *src = c->kind == K_KEY ? &d->keys_midi : &d->keys_port;
            if (c->v) {
                if (!(p->keys & bit))
                    p->key_vel[c->a] = (uint8_t)c->v;    /* (set before the key's bit) */
                *src |= bit;
            } else {
                *src &= ~bit;
            }
            fp_apply_keys(d);
        }
        break;
    case K_ALLOFF:                                       /* MIDI all notes off / Notes as keys turned off: what MIDI held */
        d->keys_midi = 0;
        fp_apply_keys(d);
        break;
    case K_PARAM:                                        /* a firmware parameter's port (fm1params.h): a = slot */
        fpp_cmd(d, c->a, c->v);
        break;
    }
}

/* the panel block from the running core (clock thread) */
static void fp_panel_fill(fp_dev_t *d, fp_panel_t *pb)
{
    const fm1core_t *c = d->c;
    const fm1panel_t *p = c->panel;
    int r, col, i;
    memset(pb, 0, sizeof *pb);
    if (c->keymap)
        for (r = 1; r <= FM1P_NLINE; r++)
            for (col = 0; col < FM1P_NCOL; col++) {
                int id = c->keymap[r * FM1P_NCOL + col];
                uint8_t v = p->led[col][r - 1];
                if (id >= FM1P_NB && id < FM1P_NB + FM1P_NKEY)
                    pb->led_key[id - FM1P_NB] = v;
                else if (id >= 0 && id < FM1P_NB)
                    for (i = 0; i < FM1P_NB; i++)
                        if (p->btn_id[i] == id)
                            pb->led_btn[i] = v;
            }
    pb->led_play_green = p->led_play_green;
    pb->flags = (uint8_t)(1u | (c->halted && c->halted() ? 2u : 0u) | (fp_notes_on ? 4u : 0u));
    pb->keys_held = p->keys;
    for (i = 0; i < FM1P_NB; i++)
        if (p->buttons >> p->btn_id[i] & 1u)
            pb->buttons_held |= 1u << i;
    memcpy(pb->enc_turns, d->turns, sizeof pb->enc_turns);
    pb->master = p->master;
    snprintf(pb->firmware_id, sizeof pb->firmware_id, "%s", c->id ? c->id : "");
    snprintf(pb->firmware_name, sizeof pb->firmware_name, "%s", c->name ? c->name : "");
    for (i = 0; i < FM1P_NB; i++)
        snprintf(pb->button_names[i], sizeof pb->button_names[i], "%s", c->button_names[i] ? c->button_names[i] : "");
    if (c->param_epoch && c->knob_target && c->params) {  /* the knob captions, re-read when the core's epoch moved */
        uint32_t ep = c->param_epoch();
        if (!d->have_epoch || ep != d->epoch_seen) {
            char cap[FM1P_NE][20];
            memset(cap, 0, sizeof cap);
            for (r = 0; r < FM1P_NE - 1; r++) {
                int32_t t = c->knob_target(r);
                if (t >= 0 && (uint32_t)t < c->nparams) {
                    const fm1param_t *pa = &c->params[t];
                    if ((pa->flags & FM1P_META) && pa->target) {
                        int32_t u = pa->target();
                        if (u >= 0 && (uint32_t)u < c->nparams)
                            pa = &c->params[u];
                    }
                    snprintf(cap[r], sizeof cap[r], "%s", pa->name ? pa->name : "");
                }
            }
            if (memcmp(cap, d->caption, sizeof cap)) {
                memcpy(d->caption, cap, sizeof cap);
                d->label_epoch++;
            }
            d->epoch_seen = ep;
            d->have_epoch = 1;
        }
    }
    memcpy(pb->knob_caption, d->caption, sizeof pb->knob_caption);
    pb->label_epoch = d->label_epoch;
    pb->boots = fp_boots;
}

static void fp_dbg(const char *what, float v);
static void fp_run_ms(fp_dev_t *d)                       /* engine/device.cpp Device::run_ms */
{
    const fm1core_t *c = d->c;
    const uint32_t ms = d->ms++;
    int frame;
    {   /* the Presets knob: one step per FP_STEP_MS of device time. The firmware takes one step per tick however big a turn
         * is, and drops steps that come closer than ~16 ms, so a burst would land on a different patch each time. */
        fm1panel_t *p = c->panel;
        int32_t want = fp_preset_want;
        if (d->track_pending) {                          /* the Algorithm knob selects the track: it goes first */
            if ((int32_t)(ms - d->track_next) >= 0) {
                int dir = d->track_pending > 0 ? 1 : -1, nt = d->track + dir;
                d->track_pending -= dir;
                p->enc[p->enc_id[FM1P_E_ALGO]] += dir * p->enc_dir[FM1P_E_ALGO];
                d->turns[FM1P_E_ALGO] += dir;
                if (nt >= 0 && nt < d->tracks) {         /* (the firmware stops at the ends) */
                    d->pos[d->track] = d->preset_at;
                    d->track = nt;
                    d->preset_at = d->pos[nt];
                    d->hold = want;                      /* the new track keeps its patch until the Presets value changes */
                }
                d->track_next = ms + FP_STEP_MS;
                if ((int32_t)(d->preset_next - ms) < (int32_t)FP_STEP_MS)   /* (the Presets steps wait for the track to settle) */
                    d->preset_next = ms + FP_STEP_MS;
            }
        } else {
            if (d->hold >= 0 && want != d->hold)
                d->hold = -1;
            if (d->hold < 0 && want != d->preset_at && (int32_t)(ms - d->preset_next) >= 0) {
                int dir = want > d->preset_at ? 1 : -1;
                p->enc[p->enc_id[FM1P_E_PRESETS]] += dir * p->enc_dir[FM1P_E_PRESETS];
                d->turns[FM1P_E_PRESETS] += dir;
                d->preset_at += dir;
                d->preset_next = ms + (d->preset_at == want && d->quiet_ms ? d->quiet_ms : d->step_ms);
                fp_dbg("preset step: now at (device ms in next line)", (float)d->preset_at);
                fp_dbg("  device ms", (float)ms);
            }
        }
    }
    double bt = BS_NOW();
    c->tick(ms);
    BS_PART(0, bt);
    bt = BS_NOW();
    frame = ms == 0 || ms - d->last_frame >= 15u;
    if (frame) {
        d->last_frame = ms;
        c->frame();
    } else {
        c->idle();
    }
    BS_PART(frame ? 1 : 2, bt);
#ifdef FM1_BURST_STATS
    fp_bs_frame = frame;
#endif
    bt = BS_NOW();
    while (d->frames_done + FM1P_BLOCK <= (uint64_t)ms * FM1P_FS / 1000u) {
        int16_t blk[FM1P_BLOCK * 2];
        uint32_t k;
        c->audio(blk, FM1P_BLOCK);
        for (k = 0; k < FM1P_BLOCK; k++) {
            uint32_t i = fp_aw % AR;
            fp_ar_l[i] = (float)blk[2 * k] * (1.0f / 32768.0f);
            fp_ar_r[i] = (float)blk[2 * k + 1] * (1.0f / 32768.0f);
            __atomic_store_n(&fp_aw, fp_aw + 1u, __ATOMIC_RELEASE);
        }
        d->frames_done += FM1P_BLOCK;
    }
    BS_PART(3, bt);
}

/* ---------------------------------------------------- who runs the core --- */
/* Latency = Safe: the worker runs the core and keeps AR_TARGET frames ahead in the ring. Latency = Low: run() runs it
 * inline, each period the device ms that fall due, and keeps only what the period takes in the ring; the worker is then
 * the helper for what must not happen on the audio thread (the screen's conversion into the shm, flash saves, loading
 * and reloading a firmware). The core belongs to one thread at a time (fm1core.h's contract): fp_owner says which. The
 * worker hands it over at a device-ms boundary (between two of its device ms, never inside one); run() hands it back at
 * the start of a period (before it ticks), when Latency goes back to Safe, a firmware is to be loaded, or the one
 * running halted. Each side reads fp_owner (acquire) before it touches the core and stops touching it before it stores
 * the other's value (release), so a device ms is never ticked twice or by two threads. */
enum { OWN_WORKER, OWN_RUN };
static int fp_owner;                                     /* (atomic) */
static volatile int fp_low_want;                         /* run(): the Latency port says Low */
static fp_dev_t fp_d;                                    /* the device: its owner's */
static int fp_cur = -1;                                  /* the core loaded: index (the worker's, read by run() in Low) */
static uint32_t fp_last_pub, fp_last_chk;                /* the device ms of the last screen publish / flash check */
static volatile uint32_t fp_low_late;                    /* Low: periods whose inline device ms took longer than the period */
#define FP_LAT_LOW (2u * FM1P_BLOCK + 2u * 45u)          /* Low: device samples from an event to the firmware (7.8 ms) */

/* Low: the screen goes to the worker through a staging copy (a seqlock: run() writes, the worker copies it out and keeps
 * the copy only if the sequence did not move meanwhile), which converts and publishes it as in Safe */
static uint16_t fp_stage_lcd[240 * 240];
static fp_panel_t fp_stage_pb;
static uint32_t fp_stage_ms, fp_stage_seq;              /* (seq atomic: odd while run() writes) */
static uint8_t fp_stage_pp[SHM_PP_SIZE];                 /* the params block (fm1params.h), with the screen */
static uint32_t fp_stage_writes, fp_stage_pp_gen;        /* what the copies are of: the panel's lcd_writes, fpp_gen */
static int fp_stage_have;                                /* (0: copy both, e.g. after a power-on) */
static void fp_stage_screen(const fp_dev_t *d, const fp_panel_t *pb)
{
    uint32_t q = __atomic_load_n(&fp_stage_seq, __ATOMIC_RELAXED);
    const uint32_t w = d->c->panel->lcd_writes;
    __atomic_store_n(&fp_stage_seq, q + 1u, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    if (!fp_stage_have || w != fp_stage_writes)          /* (the screen only when the core drew: 115 KB) */
        memcpy(fp_stage_lcd, d->c->panel->lcd, sizeof fp_stage_lcd);
    fp_stage_writes = w;
    fp_stage_pb = *pb;
    if (fpp_n && (!fp_stage_have || fpp_gen != fp_stage_pp_gen))
        memcpy(fp_stage_pp, fpp_blk, sizeof fp_stage_pp);
    fp_stage_pp_gen = fpp_gen;
    fp_stage_have = 1;
    fp_stage_ms = d->ms;
    __atomic_store_n(&fp_stage_seq, q + 2u, __ATOMIC_RELEASE);
}
/* Low: a flash save the worker does from a consistent copy of the flash (run() counts fp_core_seq up before and after
 * its inline device ms: odd while it runs the core; a copy taken while it stayed even and unchanged is consistent) */
static uint32_t fp_core_seq;                             /* (atomic) */
static uint8_t *fp_flash_mem;                            /* the core's flash (c->flash(), read at power-on) */
static volatile int fp_flash_req;                        /* run() -> worker: save it (with this patch index) */
static volatile int32_t fp_flash_req_pos;

/* one device ms on the device's owner: the commands due, the clock, the screen every 16 ms, the flash every 2 s.
 * low: run()'s (inline): no I/O here, the screen and the flash are handed to the worker */
static void fp_dev_step(fp_dev_t *d, int low)
{
    uint32_t i;
#ifdef FM1_BURST_STATS
    const double w0 = BS_NOW(), c0 = fp_bs_now(CLOCK_THREAD_CPUTIME_ID);
    memset(fp_bs_part, 0, sizeof fp_bs_part);
#endif
    /* the commands due by this device ms (the sample it starts at), in the order they came */
    const uint32_t now = d->base + (uint32_t)((uint64_t)d->ms * FM1P_FS / 1000u);
    while (__atomic_load_n(&fp_qr, __ATOMIC_RELAXED) != __atomic_load_n(&fp_qw, __ATOMIC_ACQUIRE)) {
        uint32_t r = __atomic_load_n(&fp_qr, __ATOMIC_RELAXED);
        const fp_cmd_t *c = &fp_q[r % CQ];
        int32_t early = (int32_t)(c->due - now);
        if (early > 0)
            break;
        if (early < -(int32_t)(FM1P_FS / 1000u) && d->ms > 0u)
            fp_late++;
        /* (clock pulses more than 20 ms late, e.g. those queued while a firmware loaded, are dropped: a burst of
         * them would read as a wild tempo) */
        if (!(c->kind == K_MIDI && (uint32_t)c->v == 0xF80Fu && early < -20 * (int32_t)(FM1P_FS / 1000u)))
            fp_do(d, c);
        __atomic_store_n(&fp_qr, r + 1u, __ATOMIC_RELEASE);
    }
    if (d->btn_held) {
        uint32_t was = d->btn_held;
        for (i = 0; i < FM1P_NB; i++)
            if ((d->btn_held >> i & 1u) && (int32_t)(d->ms - d->btn_release[i]) >= 0)
                d->btn_held &= ~(1u << i);
        if (was != d->btn_held)
            fp_apply_buttons(d);
    }
    fp_run_ms(d);
#ifdef FM1_BURST_STATS
    {
        const double pt = BS_NOW();
#endif
    fpp_tick(d, d->last_frame == d->ms - 1u, low);      /* the firmware parameters (fm1params.h): read back, waiting writes */
#ifdef FM1_BURST_STATS
        const double pd = BS_NOW() - pt;
        fp_bs.params_sum_us += pd;
        if (pd > fp_bs.params_max_us)
            fp_bs.params_max_us = pd;
    }
#endif
    fp_dev_ms = d->ms;
    if (d->ms == d->boot_ms)
        fp_ready_boots = fp_boots;
    if (d->ms - fp_last_pub >= 16u) {
        fp_panel_t pb;
        double bt = BS_NOW();
        fp_last_pub = d->ms;
        fp_panel_fill(d, &pb);
        if (low)
            fp_stage_screen(d, &pb);
        else
            fp_publish(d->c->panel->lcd, d->c->panel->lcd_writes, &pb, fpp_blk, fpp_gen, d->ms, 0);
        BS_PART(4, bt);
    }
    if (d->ms - fp_last_chk >= 2000u) {                  /* sounds / settings the firmware saved: keep them */
        fp_last_chk = d->ms;
        const uint32_t dirty = d->c->flash_dirty ? d->c->flash_dirty() : d->saved_dirty;
        if (dirty != d->saved_dirty) {
            if (!low) {
                d->saved_dirty = dirty;
                fp_flash_save(d->c, d->flash_path);
                fp_pos_save(d);
            } else if (fp_flash_mem && !fp_flash_req) {   /* (still saving the last one: at the next check) */
                d->saved_dirty = dirty;
                fp_flash_req_pos = d->preset_at;
                fp_flash_req = 1;
            }
        }
    }
#ifdef FM1_BURST_STATS
        {
            const double w = BS_NOW() - w0, cpu = fp_bs_now(CLOCK_THREAD_CPUTIME_ID) - c0;
            uint32_t b = (uint32_t)(w / BURST_BIN_US);
            int k;
            fp_bs.hist[b < BURST_NBIN ? b : BURST_NBIN - 1u]++;
            fp_bs.n++;
            fp_bs.n_frame += (uint64_t)fp_bs_frame;
            fp_bs.sum_us += w;
            fp_bs.sum_cpu_us += cpu;
            for (k = 0; k < 5; k++)
                fp_bs.part_us[k] += fp_bs_part[k];
            if (fp_bs_part[1] > fp_bs.max_frame_part_us)
                fp_bs.max_frame_part_us = fp_bs_part[1];
            if (fp_bs_part[2] > fp_bs.max_idle_part_us)
                fp_bs.max_idle_part_us = fp_bs_part[2];
            if (fp_bs_part[4] > fp_bs.max_publish_us)
                fp_bs.max_publish_us = fp_bs_part[4];
            fp_bs_period(d->ms - 1u, cpu, fp_bs_frame);
            if (w > fp_bs.max_us) {
                fp_bs.max_us = w;
                fp_bs.max_cpu_us = cpu;
                memcpy(fp_bs.max_part_us, fp_bs_part, sizeof fp_bs_part);
                fp_bs.max_ms = d->ms - 1u;
                fp_bs.max_frame = fp_bs_frame;
            }
            fp_bs.debt_us += w - 1000.0;
            if (fp_bs.debt_us > 0) {
                if (++fp_bs.behind > fp_bs.max_behind)
                    fp_bs.max_behind = fp_bs.behind;
                if (fp_bs.debt_us > fp_bs.max_debt_us)
                    fp_bs.max_debt_us = fp_bs.debt_us;
            } else {
                fp_bs.debt_us = 0;
                fp_bs.behind = 0;
            }
            if (w > 1000.0) {
                if (++fp_bs.over > fp_bs.max_over)
                    fp_bs.max_over = fp_bs.over;
            } else {
                fp_bs.over = 0;
            }
        }
#endif
}

/* Low, on the worker: publish what run() staged, save the flash it asked for */
static void fp_helper(void)
{
    static uint16_t lcd[240 * 240];
    static fp_panel_t pb;
    static uint8_t pp[SHM_PP_SIZE];
    static uint32_t done_seq, writes, pp_gen, boots;
    static int have;                                     /* lcd and pp are the copies of writes / pp_gen, of power-on boots */
    uint32_t q = __atomic_load_n(&fp_stage_seq, __ATOMIC_ACQUIRE), ms, w, g, b;
    if (q != done_seq && !(q & 1u)) {
        w = fp_stage_writes;
        g = fp_stage_pp_gen;
        b = fp_stage_pb.boots;
        if (b != boots)
            have = 0;                                    /* (another power-on: its counts start again) */
        if (!have || w != writes)
            memcpy(lcd, fp_stage_lcd, sizeof lcd);
        pb = fp_stage_pb;
        if (fpp_n && (!have || g != pp_gen))
            memcpy(pp, fp_stage_pp, sizeof pp);
        ms = fp_stage_ms;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(&fp_stage_seq, __ATOMIC_RELAXED) == q) {
            done_seq = q;
            writes = w;
            pp_gen = g;
            boots = b;
            have = 1;
            if (fpp_n)
                fpp_texts(fp_d.c, pp);                   /* (the value texts run() left to us) */
            fp_publish(lcd, writes, &pb, pp, pp_gen, ms, 0);
        } else {
            have = 0;                                    /* (torn: copy both again) */
        }
    }
    if (fp_flash_req && fp_flash_mem) {
        uint8_t *buf = (uint8_t *)malloc(fp_d.c->flash_size);
        int tries;
        for (tries = 0; buf && tries < 50; tries++) {
            uint32_t a = __atomic_load_n(&fp_core_seq, __ATOMIC_ACQUIRE);
            if (!(a & 1u)) {
                memcpy(buf, fp_flash_mem, fp_d.c->flash_size);
                __atomic_thread_fence(__ATOMIC_ACQUIRE);
                if (__atomic_load_n(&fp_core_seq, __ATOMIC_RELAXED) == a)
                    break;
            }
            usleep(300);
        }
        if (buf && tries < 50) {
            char tmp[900];
            FILE *f;
            snprintf(tmp, sizeof tmp, "%s.tmp", fp_d.flash_path);
            if ((f = fopen(tmp, "wb"))) {
                if (fwrite(buf, 1, fp_d.c->flash_size, f) == fp_d.c->flash_size && fclose(f) == 0)
                    rename(tmp, fp_d.flash_path);
                else
                    unlink(tmp);
            }
            if (fp_d.keeps_patch) {
                char pp[900];
                fp_pos_path(&fp_d, pp, sizeof pp);
                if ((f = fopen(pp, "w"))) {
                    fprintf(f, "%d\n", (int)fp_flash_req_pos);
                    fclose(f);
                }
            }
        }
        free(buf);
        fp_flash_req = 0;
    }
}

static void fp_sleep_ms(void)
{
    struct timespec nx;
    clock_gettime(CLOCK_MONOTONIC, &nx);
    nx.tv_nsec += 1000000L;
    if (nx.tv_nsec >= 1000000000L) {
        nx.tv_nsec -= 1000000000L;
        nx.tv_sec++;
    }
    clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &nx, 0);
#ifdef FM1_BURST_STATS
    {   /* the wake-up's lateness; and a sleeping worker owes nothing (the debt counts work only) */
        double late = BS_NOW() - ((double)nx.tv_sec * 1e6 + (double)nx.tv_nsec * 1e-3);
        if (late > fp_bs.max_wake_late_us)
            fp_bs.max_wake_late_us = late;
        fp_bs.debt_us = 0;
        fp_bs.behind = 0;
        fp_bs.over = 0;
    }
#endif
}

/* ---------------------------------------------------- the worker's CPU --- */
/* The worker is created by activate() on the host's thread (jalv: its main thread, SCHED_OTHER nice 0). Unaided, the
 * scheduler puts it on whatever CPU is free: on big.LITTLE boards (the Duet's MT8183) often a little core, at a low
 * clock, preempted by the UI; its 1 ms sleeps woke up to 5.5 ms late. That, more than the firmwares' own work, set how
 * far the ring was drawn down. What it gets (FM1_WORKER_SCHED=fifo|uclamp|nice|other, else uclamp), each step
 * degrading to the next when the system refuses it:
 *   fifo    SCHED_FIFO below the host's audio thread (run()'s policy is read at its first call; at most FP_WORKER_FIFO,
 *           audio priority - 1), so it never delays the audio but runs before every ordinary thread; RT tasks also
 *           get the big cores and the top clock (uclamp min 1024 for RT by default). Not when run() isn't RT.
 *   uclamp  SCHED_OTHER with sched_setattr's util_min = 1024: the scheduler places it on a big core at a high clock
 *           (no privilege needed; a kernel without uclamp refuses it)
 *   nice    SCHED_OTHER at nice -10 (needs RLIMIT_NICE; jalv in zynthian: 39 allowed)
 *   other   as created
 * Measured on the Duet (results 2026-12-14): uclamp halved the worker's CPU time (GR!MM 32 -> 15 %, ZEN-1 42 -> 15 %)
 * and ZEN-1's worst preset burst (30 -> 8.5 ms); fifo did the same and also cut the late wake-ups (2.6-3 -> 0.8 ms),
 * but runs before everything that isn't RT, with no RT throttling on some kernels: uclamp is the default, fifo opt-in;
 * nice -10 alone changed nothing measurable. */
#define FP_WORKER_FIFO 10
enum { WS_OTHER, WS_NICE, WS_UCLAMP, WS_FIFO };
static const char *const fp_ws_name[] = {"other", "nice", "uclamp", "fifo"};
static volatile int fp_run_policy = -1, fp_run_prio;      /* run()'s thread, read at its first call */
static volatile int fp_ws_got = -1;                       /* what the worker has (WS_*, the debug hook), -1 not yet */
#ifndef SCHED_FLAG_UTIL_CLAMP_MIN
#define SCHED_FLAG_UTIL_CLAMP_MIN 0x20
#endif
struct fp_sched_attr {                                   /* (struct sched_attr, linux/sched/types.h; musl has no wrapper) */
    uint32_t size, sched_policy;
    uint64_t sched_flags;
    int32_t sched_nice;
    uint32_t sched_priority;
    uint64_t sched_runtime, sched_deadline, sched_period;
    uint32_t sched_util_min, sched_util_max;
};
static int fp_ws_want(void)
{
    const char *e = getenv("FM1_WORKER_SCHED");
    int i;
    for (i = 0; e && i < 4; i++)
        if (!strcmp(e, fp_ws_name[i]))
            return i;
    return WS_UCLAMP;
}
/* once run() was called (the audio's policy known; or 2 s after the worker's start: a host that doesn't run us yet);
 * returns 1 when done */
static int fp_worker_sched(const struct timespec *t0)
{
    int want = fp_ws_want(), pol = fp_run_policy;
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    if (pol < 0 && t.tv_sec - t0->tv_sec < 2 && want == WS_FIFO)
        return 0;
    if (want == WS_FIFO) {
        if (pol == SCHED_FIFO || pol == SCHED_RR) {
            struct sched_param sp;
            int p = fp_run_prio - 1 < FP_WORKER_FIFO ? fp_run_prio - 1 : FP_WORKER_FIFO;
            sp.sched_priority = p;
            if (p >= 1 && pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp) == 0) {
                fp_ws_got = WS_FIFO;
                return 1;
            }
        }
        want = WS_UCLAMP;
    }
    if (want == WS_UCLAMP) {
        struct fp_sched_attr a;
        memset(&a, 0, sizeof a);
        a.size = sizeof a;
        a.sched_policy = SCHED_OTHER;
        a.sched_flags = SCHED_FLAG_UTIL_CLAMP_MIN;
        a.sched_util_min = 1024;
#ifdef SYS_sched_setattr
        if (syscall(SYS_sched_setattr, 0, &a, 0) == 0) {
            fp_ws_got = WS_UCLAMP;
            return 1;
        }
#endif
        want = WS_NICE;
    }
    if (want == WS_NICE && setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), -10) == 0) {
        fp_ws_got = WS_NICE;
        return 1;
    }
    fp_ws_got = WS_OTHER;
    return 1;
}

static void *fp_worker(void *arg)
{
    fp_dev_t *d = &fp_d;
    int sched_done = 0;
    struct timespec t0;
    (void)arg;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    while (!fp_stop) {
        uint32_t fill;
        int want;
        if (!sched_done)
            sched_done = fp_worker_sched(&t0);
#ifdef FM1_BURST_STATS
        if (fp_bs_reset) {
            fp_bs_worker_reset();
            fp_bs_reset = 0;
        }
#endif
        if (__atomic_load_n(&fp_owner, __ATOMIC_ACQUIRE) == OWN_RUN) {   /* Low: run() has the core; the helper's work */
            fp_helper();
            fp_sleep_ms();
            continue;
        }
        if (fp_flash_req)                                /* (a save asked for in Low, not done before the hand-back) */
            fp_helper();
        fill = __atomic_load_n(&fp_aw, __ATOMIC_RELAXED) - __atomic_load_n(&fp_ar, __ATOMIC_ACQUIRE);
        want = fp_want;
        if (want >= fp_ncores)
            want = fp_ncores - 1;
        if (want >= 0 && (want != fp_cur || (d->c && d->c->halted && d->c->halted()))) {
#ifdef FM1_BURST_STATS
            double bo = BS_NOW();
#endif
            fp_dev_close(d);                             /* (a halted firmware rebooted itself: power it on again) */
            fp_flash_mem = 0;
            fp_booted = 0;
            fp_boots++;
            fp_publish_off();
            fpp_reset();
            fp_stage_have = 0;                           /* (Low's staging: the new core's counts start again) */
            fp_cur = want;                               /* a core that fails to load is not retried until the port changes */
#ifdef FM1_BURST_STATS
            fp_bs.primed = 0;
            fp_bs.boots++;
#endif
            if (fp_dev_open(d, want)) {
                fp_booted = 1;
                fp_last_pub = fp_last_chk = 0;
                fp_flash_mem = d->c->flash ? d->c->flash() : 0;
            }
#ifdef FM1_BURST_STATS
            fp_bs.open_us = BS_NOW() - bo;
#endif
            continue;
        }
        if (fp_low_want && d->c) {                       /* Latency = Low: hand the core to run(), at this ms boundary */
            __atomic_store_n(&fp_owner, OWN_RUN, __ATOMIC_RELEASE);
            continue;
        }
#ifdef FM1_BURST_STATS
        if (d->c && fill >= AR_TARGET)
            fp_bs.primed = 1;
#endif
        if (d->c && fill < AR_TARGET) {
            fp_dev_step(d, 0);
            continue;
        }
        fp_sleep_ms();
    }
    /* (deactivate: run() is no longer called, the core is the worker's again) */
    __atomic_store_n(&fp_owner, OWN_WORKER, __ATOMIC_RELEASE);
    if (fp_flash_req)
        fp_helper();
    fp_dev_close(d);
    fp_flash_mem = 0;
    fp_cur = -1;
    return 0;
}

/* ------------------------------------------------------------------- audio --- */
#define FP_TRIM 2.0f                                     /* +6 dB: the device's line level sits low next to Zynthian's other synths */
typedef struct {
    LV2_URID_Map *map;
    LV2_URID midi_ev, k_fw, k_fw_id, k_patch, k_params, t_int, t_str;
    LV2_URID t_obj, t_blank, t_float, t_double, t_long;
    LV2_URID tm_pos, tm_frame, tm_speed, tm_bar, tm_barbeat, tm_unit, tm_bpb, tm_bpm;
    double rate;
    int clock;                                           /* the Clock port's value (CLK_*) */
    struct {                                             /* the host's transport (time:Position) and the clock made from it */
        int known;                                       /* a position with a speed came */
        int rolling;
        int started;                                     /* the firmware was sent Start / Continue (and no Stop since) */
        double qbpm;                                     /* quarter notes per minute (0: none yet) */
        double q;                                        /* the host's position in quarter notes at `frame` (extrapolated) */
        double cq;                                       /* the clock's: q while rolling; runs on at the tempo while stopped */
        int64_t k;                                       /* the next pulse: when cq reaches k / 24 */
        int64_t cont_k;                                  /* >= 0: Continue goes out with pulse cont_k (a start or locate
                                                          * elsewhere than 0: on the next sixteenth) */
        uint32_t frame;                                  /* in this run() */
        uint32_t boots;                                  /* fp_boots the firmware was last told the transport at */
    } tr;
    const LV2_Atom_Sequence *in;
    float *out[2];
    const float *cp[FP_NCTL];
    float last[FP_NCTL];
    int have_last;
    double ratio;                                        /* source frames per output frame (44100 / host rate) */
    double t;
    float pl, pr, nl, nr;
    int primed;
    uint32_t rd, last_due;                               /* fp_ar as run() began; the last due time given */
    int low;                                             /* run() runs the core (Latency = Low, handed over) */
    char bundle[600];
} fp_t;

/* n host frames in device frames (44.1 kHz), at most half the ring */
static uint32_t fp_dev_frames(const fp_t *z, uint32_t n)
{
    double p = ceil((double)n * z->ratio);
    return p < (double)(AR / 2u) ? (uint32_t)p : AR / 2u;
}

static void fp_pull(float *l, float *r)
{
    uint32_t rd = __atomic_load_n(&fp_ar, __ATOMIC_RELAXED), wr = __atomic_load_n(&fp_aw, __ATOMIC_ACQUIRE);
    if (wr == rd) {
        *l = *r = 0.0f;
        fp_underruns++;
#ifdef FM1_BURST_STATS
        fp_bs.underruns++;
        if (fp_bs.primed)
            fp_bs.underruns_primed++;
#endif
        return;
    }
    *l = fp_ar_l[rd % AR] * FP_TRIM;
    *r = fp_ar_r[rd % AR] * FP_TRIM;
    __atomic_store_n(&fp_ar, rd + 1u, __ATOMIC_RELEASE);
}

/* the due time of what run() queues for frame f of this cycle (see fp_cmd_t); never before what it queued last, so the
 * queue stays in order (fp_ar stands still in an underrun) */
static void fp_due_at(fp_t *z, uint32_t f)
{
    uint32_t due = z->rd + (uint32_t)lrint((double)f * z->ratio) + (z->low ? FP_LAT_LOW : FP_LAT);
    if ((int32_t)(due - z->last_due) < 0)
        due = z->last_due;
    z->last_due = fp_due = due;
}

/* ------------------------------------------------------------------- the clock --- */
/* Clock = Transport: MIDI clock as a DAW sends it to an FM-1 over USB, made from the host's time:Position (jalv sends one
 * in each period where the transport started, stopped, moved or changed tempo, nothing while it rolls on: the position is
 * extrapolated in between, as eDrumSynth does). 24 pulses (F8) a quarter note, placed at their frames, so they reach the
 * firmware through the timed queue at 1 ms accuracy; the pulses go on at the tempo while the transport stands (as zynseq's
 * and most DAWs' clock outputs do: the firmwares measure the tempo from them). A start at 0: Start (FA) and pulse 0. A start
 * or a locate elsewhere: Song Position (F2, sixteenths), the pulses on the host's grid, Continue (FB) with the pulse of the
 * next sixteenth. A locate while rolling: Stop (FC) first. A stop: FC. */
#define FP_PK_RT(st) (0x0Fu | (uint32_t)(st) << 8)       /* a USB-MIDI packet: CIN F, one byte */
static void fp_clk(fp_t *z, uint32_t f, uint32_t pkt)
{
    fp_due_at(z, f);
    fp_push(K_MIDI, 0, (int32_t)pkt);
}
static void fp_clk_spp(fp_t *z, uint32_t f, double q)   /* Song Position: the sixteenth at or before q */
{
    double s = floor(q * 4.0 + 1e-6);
    uint32_t v = s < 0 ? 0u : s > 16383 ? 16383u : (uint32_t)s;
    fp_clk(z, f, 0x03u | 0xF2u << 8 | (v & 0x7Fu) << 16 | (v >> 7 & 0x7Fu) << 24);
}
/* the transport started (or the firmware is to be told it rolls) at frame f, at position q */
static void fp_clk_start(fp_t *z, uint32_t f, double q)
{
    z->tr.q = z->tr.cq = q;
    z->tr.k = (int64_t)ceil(q * 24.0 - 1e-6);           /* the next pulse on the host's grid */
    if (q < 0.5 / 24.0) {                                /* at the song's start (within half a pulse): Start, pulse 0 */
        fp_clk(z, f, FP_PK_RT(0xFA));
        z->tr.cont_k = -1;
        if (z->tr.k > 0)
            z->tr.k = 0;                                 /* (pulse 0 is due at once) */
    } else {                                             /* elsewhere: the next sixteenth, Continue with its pulse */
        double s = ceil(q * 4.0 - 1e-6);
        fp_clk_spp(z, f, s / 4.0);
        z->tr.cont_k = (int64_t)s * 6;
    }
    z->tr.started = 1;
}
static void fp_clk_stop(fp_t *z, uint32_t f)
{
    if (z->tr.started)
        fp_clk(z, f, FP_PK_RT(0xFC));
    z->tr.started = 0;
    z->tr.cont_k = -1;
}
/* the pulses (and a pending Continue) up to frame `to` of this run(); the positions move on */
static void fp_clk_advance(fp_t *z, uint32_t to)
{
    double qpf, end;
    if (to <= z->tr.frame)
        return;
    qpf = z->tr.qbpm / 60.0 / z->rate;                   /* quarter notes per frame */
    end = z->tr.cq + (double)(to - z->tr.frame) * qpf;
    if (z->clock == CLK_TRANSPORT && z->tr.known && qpf > 0.0)
        while ((double)z->tr.k / 24.0 < end) {
            double fr = (double)z->tr.frame + ((double)z->tr.k / 24.0 - z->tr.cq) / qpf;
            uint32_t f = fr <= (double)z->tr.frame ? z->tr.frame : fr >= (double)to ? to - 1u : (uint32_t)fr;
            if (z->tr.cont_k >= 0 && z->tr.k >= z->tr.cont_k) {
                fp_clk(z, f, FP_PK_RT(0xFB));
                z->tr.cont_k = -1;
            }
            fp_clk(z, f, FP_PK_RT(0xF8));
            z->tr.k++;
        }
    if (z->tr.rolling)
        z->tr.q += (double)(to - z->tr.frame) * qpf;
    z->tr.cq = end;
    z->tr.frame = to;
}
static int fp_atom_num(const fp_t *z, const LV2_Atom *a, double *v)
{
    if (!a)
        return 0;
    if (a->type == z->t_float)
        *v = ((const LV2_Atom_Float *)a)->body;
    else if (a->type == z->t_double)
        *v = ((const LV2_Atom_Double *)a)->body;
    else if (a->type == z->t_int)
        *v = ((const LV2_Atom_Int *)a)->body;
    else if (a->type == z->t_long)
        *v = (double)((const LV2_Atom_Long *)a)->body;
    else
        return 0;
    return *v == *v;
}
/* a time:Position at frame f (after fp_clk_advance(f)) */
static void fp_position(fp_t *z, const LV2_Atom_Object *obj, uint32_t f)
{
    const LV2_Atom *bpm = 0, *speed = 0, *frame = 0, *bar = 0, *beat = 0, *bpb = 0, *unit = 0;
    double v, u = 4.0, q = z->tr.q, b, bb, per_bar = 4.0;
    int was_known = z->tr.known, roll = z->tr.rolling, jump;
    lv2_atom_object_get(obj, z->tm_bpm, &bpm, z->tm_speed, &speed, z->tm_frame, &frame, z->tm_bar, &bar,
                        z->tm_barbeat, &beat, z->tm_bpb, &bpb, z->tm_unit, &unit, 0);
    if (fp_atom_num(z, unit, &v) && v >= 1.0 && v <= 64.0)
        u = v;
    if (fp_atom_num(z, bpm, &v) && v >= 1.0 && v < 1000.0)
        z->tr.qbpm = v * 4.0 / u;
    if (fp_atom_num(z, speed, &v)) {
        z->tr.known = 1;
        roll = v > 0.0;
    }
    if (fp_atom_num(z, bar, &b) && fp_atom_num(z, beat, &bb)) {
        if (fp_atom_num(z, bpb, &v) && v > 0.0)
            per_bar = v;
        q = (b * per_bar + bb) * 4.0 / u;
    } else if (fp_atom_num(z, frame, &v) && z->tr.qbpm > 0.0) {
        q = v / z->rate * z->tr.qbpm / 60.0;             /* no bar and beat: the frame at the tempo */
    }
    if (!z->tr.known)
        return;
    jump = !was_known || fabs(q - z->tr.q) > 0.5 / 24.0; /* more than half a pulse away from where the host should be */
    if (z->clock != CLK_TRANSPORT) {                     /* (only followed: the clock starts from it when switched on) */
        z->tr.q = z->tr.cq = q;
        z->tr.rolling = roll;
        return;
    }
    if (roll && (!z->tr.rolling || !was_known)) {        /* start */
        z->tr.rolling = 1;
        fp_clk_start(z, f, q);
    } else if (roll && jump) {                           /* a locate while rolling */
        fp_clk_stop(z, f);
        fp_clk_start(z, f, q);
    } else if (!roll && z->tr.rolling) {                 /* stop (the pulses run on from where they are) */
        z->tr.rolling = 0;
        fp_clk_stop(z, f);
        if (jump)
            fp_clk_spp(z, f, q);
        z->tr.q = q;
    } else if (!roll && jump) {                          /* a locate while stopped */
        fp_clk_spp(z, f, q);
        z->tr.q = q;
    } else {                                             /* the same place (a tempo change, a small correction) */
        z->tr.q = q;
        if (roll)
            z->tr.cq = q;
    }
}
/* The firmware's own clock setting, where the plugin can set it safely: Felucca and FMini follow USB clock only with
 * CLK (G_CLOCK, global 2) = USB. Their editor SysEx (editor.c ED_SET: F0 7D 46 4C 03 scope=1 id=2 value as 14 bits LSB
 * first + 8192, F7) sets it in RAM as the GLO page would; it is part of the project, so it reaches the flash only
 * through the firmware's own autosave. Clock Off sets it back to INT. (Changing it stops the firmware's sequencer.)
 * The other firmwares' settings are set by hand (see the help page). */
static void fp_clk_setting(fp_t *z)
{
    int i = fp_loaded;
    uint32_t v = z->clock == CLK_OFF ? 0u : 1u;          /* INT / USB */
    if (i < 0 || i >= fp_ncores || (strcmp(fp_core_id[i], "felucca") && strcmp(fp_core_id[i], "fmini")))
        return;
    fp_push(K_MIDI, 0, (int32_t)(0x04u | 0xF0u << 8 | 0x7Du << 16 | 0x46u << 24));
    fp_push(K_MIDI, 0, (int32_t)(0x04u | 0x4Cu << 8 | 0x03u << 16 | 0x01u << 24));
    fp_push(K_MIDI, 0, (int32_t)(0x04u | 0x02u << 8 | v << 16 | 0x40u << 24));
    fp_push(K_MIDI, 0, (int32_t)(0x05u | 0xF7u << 8));
}
/* a firmware came up (a power-on, a firmware switch, a reboot): its clock setting; and if the transport rolls, tell it,
 * as a locate */
static void fp_clk_resync(fp_t *z)
{
    uint32_t b = fp_ready_boots;
    if (b == z->tr.boots)
        return;
    z->tr.boots = b;
    if (b != fp_boots)
        return;                                          /* (a firmware that is still booting: its turn comes) */
    fp_clk_setting(z);
    if (z->clock == CLK_TRANSPORT && z->tr.known && z->tr.rolling) {
        z->tr.started = 0;
        fp_clk_start(z, 0, z->tr.q);
    }
}
/* the Clock port changed (at frame 0) */
static void fp_clock_mode(fp_t *z, int mode)
{
    if (mode == z->clock)
        return;
    int was_off = z->clock == CLK_OFF;
    if (z->clock == CLK_TRANSPORT)
        fp_clk_stop(z, 0);
    z->clock = mode;
    if (was_off != (mode == CLK_OFF) && z->tr.boots == fp_boots && fp_ready_boots == fp_boots)
        fp_clk_setting(z);                               /* (a firmware still booting gets it when it is up) */
    if (mode == CLK_TRANSPORT && z->tr.known) {
        z->tr.cq = z->tr.q;
        z->tr.k = (int64_t)ceil(z->tr.cq * 24.0 - 1e-6);
        if (z->tr.rolling)
            fp_clk_start(z, 0, z->tr.q);
    }
}

static void fp_midi(fp_t *z, const uint8_t *m, uint32_t sz)
{
    uint32_t st, d1, d2, cin;
    int notes_as_keys = z->cp[C_NOTES - C_LEVEL] && *z->cp[C_NOTES - C_LEVEL] >= 0.5f;
    if (sz >= 1 && m[0] >= 0xF0u) {                      /* clock, start, stop, continue, song position: Clock = MIDI in only */
        if (z->clock == CLK_MIDI && (m[0] == 0xF8u || m[0] == 0xFAu || m[0] == 0xFBu || m[0] == 0xFCu))
            fp_push(K_MIDI, 0, (int32_t)FP_PK_RT(m[0]));
        else if (z->clock == CLK_MIDI && m[0] == 0xF2u && sz >= 3)
            fp_push(K_MIDI, 0, (int32_t)(0x03u | 0xF2u << 8 | (m[1] & 0x7Fu) << 16 | (uint32_t)(m[2] & 0x7Fu) << 24));
        return;                                          /* (SysEx and the rest are not passed) */
    }
    if (sz < 1 || m[0] < 0x80u)
        return;
    st = m[0];
    d1 = sz > 1 ? m[1] & 0x7Fu : 0;
    d2 = sz > 2 ? m[2] & 0x7Fu : 0;
    cin = st >> 4;
    if ((st & 0xF0u) == 0xB0u && (d1 == 123u || d1 == 120u))
        fp_push(K_ALLOFF, 0, 0);
    if (notes_as_keys && ((st & 0xF0u) == 0x90u || (st & 0xF0u) == 0x80u)) {
        if (d1 >= FM1P_NOTE0 && d1 < FM1P_NOTE0 + FM1P_NKEY)
            fp_push(K_KEY, (uint8_t)(d1 - FM1P_NOTE0), (st & 0xF0u) == 0x90u && d2 ? (int32_t)d2 : 0);
        return;
    }
    if (cin == 0xC || cin == 0xD)
        d2 = 0;
    fp_push(K_MIDI, 0, (int32_t)(cin | st << 8 | d1 << 16 | d2 << 24));
}

static LV2_Handle fp_instantiate(const LV2_Descriptor *d, double rate, const char *bundle, const LV2_Feature *const *f)
{
    const LV2_Options_Option *opts = 0;
    fp_t *z;
    int i;
    if (fp_instances) {
        fprintf(stderr, "fm1player: one instance per process (a core's state is static)\n");
        return 0;
    }
    z = (fp_t *)calloc(1, sizeof *z);
    if (!z)
        return 0;
    for (i = 0; f && f[i]; i++)
        if (!strcmp(f[i]->URI, LV2_URID__map))
            z->map = (LV2_URID_Map *)f[i]->data;
        else if (!strcmp(f[i]->URI, LV2_OPTIONS__options))
            opts = (const LV2_Options_Option *)f[i]->data;
    if (!z->map) {
        fprintf(stderr, "fm1player: the host gives no urid:map\n");
        free(z);
        return 0;
    }
    snprintf(z->bundle, sizeof z->bundle, "%s", bundle ? bundle : ".");
    fp_scan(z->bundle);
    if (!fp_ncores)
        fprintf(stderr, "fm1player: no *.fm1core in $FM1_CORES, %s/cores or ~/.fm1player/cores: silent\n", z->bundle);
    fpp_init(d->URI);                                    /* a firmware's URI: its parameters' ports */
    z->midi_ev = z->map->map(z->map->handle, LV2_MIDI__MidiEvent);
    z->k_fw = z->map->map(z->map->handle, FP_URI "#firmware");
    z->k_fw_id = z->map->map(z->map->handle, FP_URI "#firmware_id");
    z->k_patch = z->map->map(z->map->handle, FP_URI "#patch");
    z->k_params = z->map->map(z->map->handle, FP_URI "#params");
    z->t_int = z->map->map(z->map->handle, LV2_ATOM__Int);
    z->t_str = z->map->map(z->map->handle, LV2_ATOM__String);
    z->t_obj = z->map->map(z->map->handle, LV2_ATOM__Object);
    z->t_blank = z->map->map(z->map->handle, LV2_ATOM__Blank);
    z->t_float = z->map->map(z->map->handle, LV2_ATOM__Float);
    z->t_double = z->map->map(z->map->handle, LV2_ATOM__Double);
    z->t_long = z->map->map(z->map->handle, LV2_ATOM__Long);
    z->tm_pos = z->map->map(z->map->handle, LV2_TIME__Position);
    z->tm_frame = z->map->map(z->map->handle, LV2_TIME__frame);
    z->tm_speed = z->map->map(z->map->handle, LV2_TIME__speed);
    z->tm_bar = z->map->map(z->map->handle, LV2_TIME__bar);
    z->tm_barbeat = z->map->map(z->map->handle, LV2_TIME__barBeat);
    z->tm_unit = z->map->map(z->map->handle, LV2_TIME__beatUnit);
    z->tm_bpb = z->map->map(z->map->handle, LV2_TIME__beatsPerBar);
    z->tm_bpm = z->map->map(z->map->handle, LV2_TIME__beatsPerMinute);
#ifdef FM1_BURST_STATS
    {
        const char *e = getenv("FM1_AR_TARGET");
        if (e && atoi(e) >= FM1P_BLOCK && atoi(e) <= (int)(AR - 4u * FM1P_BLOCK))
            fp_ar_force = (uint32_t)atoi(e);
        memset(&fp_bs, 0, sizeof fp_bs);
        e = getenv("FM1_BURST_PERIOD_US");
        fp_bs.period_us = e && atof(e) >= 100.0 ? atof(e) : 256.0 * 1e6 / 48000.0;
        fp_bs.min_fill = fp_bs.min_fill_primed = ~0u;
    }
#endif
    z->rate = rate > 1000.0 ? rate : 44100.0;
    z->clock = CLK_TRANSPORT;
    z->tr.cont_k = -1;
    z->ratio = 44100.0 / (rate > 1000.0 ? rate : 44100.0);
    {                                                    /* the host's period, if it says (see AR_TARGET) */
        LV2_URID nom = z->map->map(z->map->handle, LV2_BUF_SIZE__nominalBlockLength);
        LV2_URID max = z->map->map(z->map->handle, LV2_BUF_SIZE__maxBlockLength);
        int32_t vn = 0, vm = 0;
        for (i = 0; opts && opts[i].key; i++)
            if (opts[i].type == z->t_int && opts[i].size == sizeof(int32_t) && opts[i].value) {
                if (opts[i].key == nom)
                    vn = *(const int32_t *)opts[i].value;
                else if (opts[i].key == max)
                    vm = *(const int32_t *)opts[i].value;
            }
        if (vn <= 0 && vm > 0 && vm <= (int32_t)FP_OPT_MAXP)
            vn = vm;
        fp_period_opt = vn > 0 ? fp_dev_frames(z, (uint32_t)vn) : 0u;
        __atomic_store_n(&fp_period, fp_period_opt > FP_DUET_P ? fp_period_opt : FP_DUET_P, __ATOMIC_RELAXED);
        __atomic_store_n(&fp_period_reset, 0, __ATOMIC_RELAXED);
    }
    z->last_due = fp_due = __atomic_load_n(&fp_ar, __ATOMIC_RELAXED);
    fp_instances = 1;
    fp_want = fpp_fixed;                                 /* (-1: the first firmware, once the controls ran) */
    fp_shm_open();
    return z;
}
static void fp_connect(LV2_Handle h, uint32_t port, void *data)
{
    fp_t *z = (fp_t *)h;
    if (port == P_MIDI)
        z->in = (const LV2_Atom_Sequence *)data;
    else if (port == P_OUT_L)
        z->out[0] = (float *)data;
    else if (port == P_OUT_R)
        z->out[1] = (float *)data;
    else if (port >= C_LEVEL && port < FP_NPORT)
        z->cp[port - C_LEVEL] = (const float *)data;
    else
        fpp_connect(port, data);
}
static void fp_activate(LV2_Handle h)
{
    (void)h;
    if (!fp_run_flag) {
        fp_stop = 0;
        if (pthread_create(&fp_thr, 0, fp_worker, 0) == 0)
            fp_run_flag = 1;
    }
}

static int fp_dbg_fd = -2;                              /* set FM1_DEBUG=1: /tmp/fm1player_ports.log, one line per Firmware/Presets change */
static void fp_dbg(const char *what, float v)
{
    char b[96];
    struct timespec t;
    int n;
    if (fp_dbg_fd == -2)
        fp_dbg_fd = getenv("FM1_DEBUG") ? open("/tmp/fm1player_ports.log", O_WRONLY | O_CREAT | O_APPEND, 0644) : -1;
    if (fp_dbg_fd < 0)
        return;
    clock_gettime(CLOCK_MONOTONIC, &t);
    n = snprintf(b, sizeof b, "%ld.%03ld %s = %g\n", (long)t.tv_sec, t.tv_nsec / 1000000, what, (double)v);
    if (write(fp_dbg_fd, b, (size_t)n) < 0) {}
}
/* A relative knob port's change in detents, wrap-aware: a port taken from 127 on to 0 (or back) keeps turning, so a widget can
 * turn a knob without end. ((v - last + 64) mod 128) - 64: a jump of 64 or more the other way is read as the short way round. */
static int32_t fp_wrap_delta(float v, float last)
{
    int32_t d = (int32_t)lrintf(v - last);
    d = ((d + 64) % 128 + 128) % 128 - 64;
    return d;
}
static void fp_controls(fp_t *z)
{
    int i;
    for (i = 0; i < FP_NCTL; i++) {
        float v;
        if (!z->cp[i])
            continue;
        v = *z->cp[i];
        if (i == C_LATENCY - C_LEVEL) {
            /* (read at the top of run(): fp_low_mode) */
        } else if (i == C_CLOCK - C_LEVEL) {
            int mode = (int)lrintf(v);
            fp_clock_mode(z, mode < CLK_OFF || mode > CLK_MIDI ? CLK_TRANSPORT : mode);
        } else if (i == 0) {                                    /* Level -> the MASTER pot */
            if (!z->have_last || v != z->last[0])
                fp_push(K_MASTER, 0, (int32_t)(fminf(1.0f, fmaxf(0.0f, v)) * 1023.0f + 0.5f));
        } else if (i == C_NOTES - C_LEVEL) {
            fp_notes_on = v >= 0.5f;
            if (z->have_last && v < 0.5f && z->last[i] >= 0.5f)
                fp_push(K_ALLOFF, 0, 0);
        } else if ((i >= C_ENC0 - C_LEVEL && i < C_BTN0 - C_LEVEL) || i == C_PRESETS - C_LEVEL) {   /* a knob: the change */
            if (z->have_last && v != z->last[i]) {
                int32_t dt = fp_wrap_delta(v, z->last[i]);
                if (dt && i == C_PRESETS - C_LEVEL)
                    fp_push(K_PRESET, FM1P_E_PRESETS, dt);
                else if (dt)
                    fp_push(K_ENC, fp_enc_role[i - (C_ENC0 - C_LEVEL)], dt);
            }
        } else if (i >= C_HOLD0 - C_LEVEL && i < C_KEY0 - C_LEVEL) {      /* a held button: its level */
            int on = v >= 0.5f;
            if (on != (z->have_last && z->last[i] >= 0.5f))
                fp_push(K_HOLD, (uint8_t)(i - (C_HOLD0 - C_LEVEL)), on);
        } else if (i >= C_KEY0 - C_LEVEL) {                                /* a key: 0 up, else its velocity */
            int32_t vel = (int32_t)lrintf(fminf(127.0f, fmaxf(0.0f, v)));
            int32_t was = z->have_last ? (int32_t)lrintf(fminf(127.0f, fmaxf(0.0f, z->last[i]))) : 0;
            if ((vel > 0) != (was > 0))
                fp_push(K_KEYP, (uint8_t)(i - (C_KEY0 - C_LEVEL)), vel);
        } else if (z->have_last && v >= 0.5f && z->last[i] < 0.5f) {
            fp_push(K_BTN, (uint8_t)(i - (C_BTN0 - C_LEVEL)), 0);     /* a button: rising edge */
        }
        z->last[i] = v;
    }
    if (fp_want < 0)                                     /* (no preset chosen yet: the first firmware) */
        fp_want = 0;
    z->have_last = 1;
}

/* Latency, at the top of run(): take the core from the worker (it hands it over at its next device-ms boundary) or give it
 * back. Given back before this period ticks: Latency = Safe again, a firmware to load (the worker loads it; with Low still
 * set it hands the new one over when it is up), or the one running halted (the worker powers it on again). */
static void fp_low_mode(fp_t *z)
{
    const float *lp = z->cp[C_LATENCY - C_LEVEL];
    int low = __atomic_load_n(&fp_owner, __ATOMIC_ACQUIRE) == OWN_RUN;
    fp_low_want = lp && *lp >= 0.5f;
    if (low) {
        int want = fp_want;
        if (want >= fp_ncores)
            want = fp_ncores - 1;
        if (!fp_low_want || (want >= 0 && want != fp_cur) || !fp_d.c || (fp_d.c->halted && fp_d.c->halted())) {
            __atomic_store_n(&fp_owner, OWN_WORKER, __ATOMIC_RELEASE);
            low = 0;
        }
    }
    if (low && !z->low)                                  /* taken over: what the worker rendered ahead is dropped (a jump) */
        __atomic_store_n(&fp_ar, __atomic_load_n(&fp_aw, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
    z->low = low;
}
/* Low: the device ms that fall due, so that the ring holds what this period takes (at most a 128-frame block more). No
 * I/O, no locks, no allocation: fp_dev_step(.., 1) stages the screen and asks the worker for flash saves. */
static void fp_low_ticks(fp_t *z, uint32_t n)
{
    struct timespec t0, t1;
    uint32_t need = z->ratio > 0.9999 && z->ratio < 1.0001 ? n : (uint32_t)ceil((double)n * z->ratio) + 2u, k = 0;
    const uint32_t most = need / 44u + 8u;
    uint32_t q = __atomic_load_n(&fp_core_seq, __ATOMIC_RELAXED);
    clock_gettime(CLOCK_MONOTONIC, &t0);                 /* (vDSO: no syscall) */
    __atomic_store_n(&fp_core_seq, q + 1u, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    while (__atomic_load_n(&fp_aw, __ATOMIC_RELAXED) - __atomic_load_n(&fp_ar, __ATOMIC_RELAXED) < need && k++ < most)
        fp_dev_step(&fp_d, 1);
    __atomic_store_n(&fp_core_seq, q + 2u, __ATOMIC_RELEASE);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    if ((double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) * 1e-9 > (double)n / z->rate)
        fp_low_late++;                                   /* (late: audible, as any synth's overrun; no fallback) */
}

#ifdef FM1_BURST_STATS
static void fp_run_cb0(LV2_Handle h, uint32_t n);
static void fp_run_cb(LV2_Handle h, uint32_t n)
{
    uint32_t fill;
    fp_run_cb0(h, n);
    fill = __atomic_load_n(&fp_aw, __ATOMIC_ACQUIRE) - __atomic_load_n(&fp_ar, __ATOMIC_RELAXED);
    fp_bs.runs++;
    if (fill < fp_bs.min_fill)
        fp_bs.min_fill = fill;
    if (fp_bs.primed && fill < fp_bs.min_fill_primed)
        fp_bs.min_fill_primed = fill;
}
static void fp_run_cb0(LV2_Handle h, uint32_t n)
#else
static void fp_run_cb(LV2_Handle h, uint32_t n)
#endif
{
    fp_t *z = (fp_t *)h;
    uint32_t o;
    if (fp_run_policy < 0) {                             /* (once: the audio's policy, for the worker's) */
        struct sched_param sp;
        int pol;
        if (pthread_getschedparam(pthread_self(), &pol, &sp) == 0) {
            fp_run_prio = sp.sched_priority;
            fp_run_policy = pol;
        } else {
            fp_run_policy = SCHED_OTHER;
        }
    }
    {                                                    /* the period: the ring grows with it (see AR_TARGET) */
        uint32_t p = fp_dev_frames(z, n), cur = __atomic_load_n(&fp_period, __ATOMIC_RELAXED);
        if (__atomic_load_n(&fp_period_reset, __ATOMIC_ACQUIRE)) {   /* power-on: down to this period (or the options') */
            __atomic_store_n(&fp_period_reset, 0, __ATOMIC_RELAXED);
            cur = 0;
            if (p < fp_period_opt)
                p = fp_period_opt;
        }
        if (p > cur)
            __atomic_store_n(&fp_period, p, __ATOMIC_RELAXED);
    }
    fp_low_mode(z);
    z->rd = __atomic_load_n(&fp_ar, __ATOMIC_ACQUIRE);
    z->tr.frame = 0;
    fp_due_at(z, 0);
    fp_controls(z);
    fpp_run();
    fp_clk_resync(z);
    if (z->in) {
        LV2_ATOM_SEQUENCE_FOREACH(z->in, ev)
        {
            uint32_t f = ev->time.frames < 0 ? 0u : ev->time.frames > (int64_t)n ? n : (uint32_t)ev->time.frames;
            fp_clk_advance(z, f);
            fp_due_at(z, f);
            if (ev->body.type == z->midi_ev)
                fp_midi(z, (const uint8_t *)(ev + 1), ev->body.size);
            else if ((ev->body.type == z->t_obj || ev->body.type == z->t_blank)
                     && ((const LV2_Atom_Object *)&ev->body)->body.otype == z->tm_pos)
                fp_position(z, (const LV2_Atom_Object *)&ev->body, f);
        }
    }
    fp_clk_advance(z, n);
    if (z->low)
        fp_low_ticks(z, n);
    if (!z->out[0] || !z->out[1])
        return;
    if (z->ratio > 0.9999 && z->ratio < 1.0001) {
        for (o = 0; o < n; o++)
            fp_pull(&z->out[0][o], &z->out[1][o]);
        return;
    }
    if (!z->primed) {                                    /* linear resampling: 44.1 kHz source to the host's rate */
        fp_pull(&z->nl, &z->nr);
        z->t = 1.0;
        z->primed = 1;
    }
    for (o = 0; o < n; o++) {
        while (z->t >= 1.0) {
            z->t -= 1.0;
            z->pl = z->nl;
            z->pr = z->nr;
            fp_pull(&z->nl, &z->nr);
        }
        z->out[0][o] = z->pl + (z->nl - z->pl) * (float)z->t;
        z->out[1][o] = z->pr + (z->nr - z->pr) * (float)z->t;
        z->t += z->ratio;
    }
}
static void fp_deactivate(LV2_Handle h)
{
    (void)h;
    if (fp_run_flag) {
        fp_push(K_ALLOFF, 0, 0);
        fp_stop = 1;
        pthread_join(fp_thr, 0);
        fp_run_flag = 0;
    }
}
static void fp_cleanup(LV2_Handle h)
{
    fp_deactivate(h);
    if (fp_shm) {
        munmap(fp_shm, SHM_SIZE);
        fp_shm = 0;
        unlink(fp_shm_path);
    }
    fp_instances = 0;
    free(h);
}
/* The firmware and the patch come with a bank/preset (or a host's saved state) as LV2 state:
 *   #firmware_id  string: the core's id (its file name without .fm1core), so adding or removing a core does not move it
 *   #firmware     integer: its index in the sorted list (read only when there is no #firmware_id: older states)
 *   #patch        integer: the Presets steps from power-on
 * A #firmware_id that is not among the cores found leaves the firmware and the patch as they are. */
static int fp_core_index(const char *id)
{
    int i;
    for (i = 0; i < fp_ncores; i++)
        if (!strcmp(fp_core_id[i], id))
            return i;
    return -1;
}
static LV2_State_Status fp_state_save(LV2_Handle h, LV2_State_Store_Function store, LV2_State_Handle sh, uint32_t flags, const LV2_Feature *const *f)
{
    fp_t *z = (fp_t *)h;
    int32_t fw = fp_want < 0 ? 0 : fp_want, pt = fp_preset_want;
    (void)flags; (void)f;
    if (fw < fp_ncores)
        store(sh, z->k_fw_id, fp_core_id[fw], strlen(fp_core_id[fw]) + 1, z->t_str, LV2_STATE_IS_POD | LV2_STATE_IS_PORTABLE);
    store(sh, z->k_fw, &fw, sizeof fw, z->t_int, LV2_STATE_IS_POD | LV2_STATE_IS_PORTABLE);
    store(sh, z->k_patch, &pt, sizeof pt, z->t_int, LV2_STATE_IS_POD | LV2_STATE_IS_PORTABLE);
    if (fpp_n) {                                         /* the firmware parameters (fm1params.h) */
        static char pbuf[FPP_MAX * 48];
        fpp_state_save(pbuf, sizeof pbuf);
        if (pbuf[0])
            store(sh, z->k_params, pbuf, strlen(pbuf) + 1, z->t_str, LV2_STATE_IS_POD | LV2_STATE_IS_PORTABLE);
    }
    return LV2_STATE_SUCCESS;
}
static LV2_State_Status fp_state_restore(LV2_Handle h, LV2_State_Retrieve_Function get, LV2_State_Handle sh, uint32_t flags, const LV2_Feature *const *f)
{
    fp_t *z = (fp_t *)h;
    size_t sz;
    uint32_t ty, fl;
    const int32_t *v;
    const char *id;
    (void)flags; (void)f;
    if ((id = (const char *)get(sh, z->k_fw_id, &sz, &ty, &fl)) && ty == z->t_str && sz > 1 && sz <= sizeof fp_core_id[0] && !id[sz - 1]) {
        int i = fp_core_index(id);
        fp_dbg("state firmware id -> index", (float)i);
        if (fpp_fixed >= 0 && i != fpp_fixed) {
            fprintf(stderr, "fm1player: a state of firmware '%s' for %s: ignored\n", id, fpp_fixed_id);
            return LV2_STATE_SUCCESS;
        }
        if (i < 0) {
            fprintf(stderr, "fm1player: firmware '%s' is not in %s: kept the one running\n", id, fp_cores_dir[0] ? fp_cores_dir : "the cores folders");
            return LV2_STATE_SUCCESS;                    /* (its patch would mean nothing on another firmware) */
        }
        fp_want = i;
    } else if (fpp_fixed >= 0) {
        return LV2_STATE_SUCCESS;                        /* (an index: of another plugin's list) */
    } else if ((v = (const int32_t *)get(sh, z->k_fw, &sz, &ty, &fl)) && sz == sizeof *v && ty == z->t_int) {
        fp_dbg("state firmware", (float)*v);
        fp_want = *v < 0 ? 0 : *v;
    }
    if ((v = (const int32_t *)get(sh, z->k_patch, &sz, &ty, &fl)) && sz == sizeof *v && ty == z->t_int) {
        fp_dbg("state patch", (float)*v);
        fp_preset_want = *v < 0 ? 0 : *v;
    }
    if (fpp_n) {                                         /* the firmware parameters, after the patch (none: a preset) */
        const char *pp = (const char *)get(sh, z->k_params, &sz, &ty, &fl);
        fpp_state_restore(pp && ty == z->t_str && sz > 0 && !pp[sz - 1] ? pp : 0);
    }
    return LV2_STATE_SUCCESS;
}
static const LV2_State_Interface fp_state = {fp_state_save, fp_state_restore};
static const void *fp_ext(const char *uri)
{
    return !strcmp(uri, LV2_STATE__interface) ? &fp_state : 0;
}

static const LV2_Descriptor fp_desc = {FP_URI, fp_instantiate, fp_connect, fp_activate, fp_run_cb, fp_deactivate, fp_cleanup, fp_ext};
/* one firmware with its parameters as ports (fm1params.h): the same plugin, the firmware fixed */
static const LV2_Descriptor fp_desc_felucca = {FP_URI_FELUCCA, fp_instantiate, fp_connect, fp_activate, fp_run_cb, fp_deactivate, fp_cleanup, fp_ext};
LV2_SYMBOL_EXPORT const LV2_Descriptor *lv2_descriptor(uint32_t i) { return i == 0 ? &fp_desc : i == 1 ? &fp_desc_felucca : 0; }

/* for the test harness (not part of the LV2 interface) */
LV2_SYMBOL_EXPORT int fm1player_debug(int what)
{
    if (what == 0) return fp_booted;
    if (what == 1) return (int)fp_dev_ms;
    if (what == 2) return (int)fp_underruns;
    if (what == 3) return fp_loaded;
    if (what == 4) return fp_ncores;
    if (what == 5) return (int)fp_late;
    if (what == 6) return (int)fp_low_late;
    if (what == 7) return __atomic_load_n(&fp_owner, __ATOMIC_ACQUIRE);
    if (what == 8) return fp_ws_got;
    if (what == 9) return (int)AR_TARGET;
    if (what == 10) return (int)FP_LAT;
    if (what == 11) return (int)__atomic_load_n(&fp_period, __ATOMIC_RELAXED);
    return -999;
}
#ifdef FM1_BURST_STATS
/* the stats so far; reset: start over (run()'s fields at once: call it from run()'s thread; the worker's at its next
 * turn) */
LV2_SYMBOL_EXPORT void fm1player_burst(fm1burst_t *out, int reset)
{
    *out = fp_bs;
    out->ar_target = AR_TARGET;
    if (reset) {
        fp_bs.min_fill = fp_bs.min_fill_primed = ~0u;
        fp_bs.underruns = fp_bs.underruns_primed = 0;
        fp_bs.runs = 0;
        fp_bs_reset = 1;
    }
}
#endif
