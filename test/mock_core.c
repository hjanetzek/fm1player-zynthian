/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Ronald Summers and contributors */
/* A mock firmware core for test_knobs.c, test_panel.c and test_clock.c: reports which panel role each turned knob reached (/tmp/kb/log),
 * logs every USB-MIDI packet midi_in() gets with the device ms it reaches the firmware at (/tmp/kb/midi.log: "ms packet",
 * the ms of the tick that follows),
 * logs every change of the held keys / buttons with the device ms and the key velocities (/tmp/kb/panel.log), and lights
 * its LEDs from a fixed pattern (led[col][line] = 1 + 4 col + line, PLAY green 77) through a keymap of its own, so a test
 * can check the plugin's panel block. Its buttons are wired in reverse (btn_id[label] = 13 - label). For test_latency.c it
 * checks the device clock: /tmp/kb/tick.log gets a line "ms thread" each time another thread ticks it, and "BAD ms want"
 * when a tick is not the one after the last (a double tick or a gap). For test_ring.c: a steady tone ($FM1_MOCK_TONE). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include "fm1core.h"
static fm1panel_t cp;
static void m_options(const char *p, int a, int b, int c) { (void)p, (void)a, (void)b, (void)c; }
static void m_init(int demo)
{
    int i;
    (void)demo;
    for (i = 0; i < FM1P_NB; i++) cp.btn_id[i] = (uint8_t)(FM1P_NB - 1 - i);
    for (i = 0; i < FM1P_NE - 1; i++) cp.enc_id[i] = (uint8_t)i, cp.enc_dir[i] = 1;
    cp.ready = 1;
    for (i = 0; i < FM1P_NCOL * FM1P_NLINE; i++)
        cp.led[i / FM1P_NLINE][i % FM1P_NLINE] = (uint8_t)(1 + i);
    cp.led_play_green = 77;
}
static uint32_t next_ms;                                  /* the device ms of the next tick: what a packet given now is seen at */
static void m_tick(uint32_t ms)
{
    static uint32_t pb;
    static pthread_t who;
    static int ticked;
    if (!ticked || ms != next_ms || !pthread_equal(who, pthread_self())) {
        FILE *f = fopen("/tmp/kb/tick.log", "a");
        if (f) {
            if (ticked && ms != next_ms)
                fprintf(f, "BAD %u %u\n", ms, next_ms);
            if (!ticked || !pthread_equal(who, pthread_self()))
                fprintf(f, "%u %lu\n", ms, (unsigned long)pthread_self());
            fclose(f);
        }
        who = pthread_self();
        ticked = 1;
    }
    next_ms = ms + 1u;
    int e;
    uint32_t b;
    (void)ms;
    for (e = 0; e < FM1P_NE - 1; e++)                     /* the matrix encoder e is the role e of the core's table */
        if (cp.enc[e]) { { FILE *f = fopen("/tmp/kb/log", "a"); if (f) { fprintf(f, "%d\n", e); fclose(f); } } cp.enc[e] = 0; }
    {
        static uint32_t pk;
        uint32_t kt = cp.keys_tap, bt = cp.buttons_tap;
        cp.keys_tap = cp.buttons_tap = 0;
        if (cp.keys != pk || cp.buttons != pb || kt || bt) {
            FILE *f = fopen("/tmp/kb/panel.log", "a");
            if (f) {
                fprintf(f, "%u keys %u buttons %u ktap %u btap %u vel", ms, cp.keys, cp.buttons, kt, bt);
                for (e = 0; e < FM1P_NKEY; e++) fprintf(f, " %d", cp.key_vel[e]);
                fprintf(f, "\n");
                fclose(f);
            }
        }
        pk = cp.keys;
    }
    pb = cp.buttons;
}
/* the keymap: row 0 and 5 encoders (none here); row 1: buttons 0..10; row 2: buttons 11..13, keys 0..7; row 3: keys 8..18;
 * row 4: keys 19..26 (ids: 0..13 matrix buttons, 14..40 keys) */
static int8_t km[6][FM1P_NCOL];
static int km_init(void)
{
    int r, c, k = 0, b = 0;
    memset(km, -1, sizeof km);
    for (r = 1; r <= 4; r++)
        for (c = 0; c < FM1P_NCOL; c++) {
            if (b < FM1P_NB) km[r][c] = (int8_t)b++;
            else if (k < FM1P_NKEY) km[r][c] = (int8_t)(FM1P_NB + k++);
        }
    return 1;
}
/* parameters: K1 shows "Cutoff", K2 a meta entry standing for "Reso", the rest navigation; the epoch moves on SELECT turns */
static int32_t pv;
static int32_t m_get(void) { return pv; }
static void m_set(int32_t v) { pv = v; }
static int32_t m_meta_target(void) { return 1; }
static const fm1param_t mparams[3] = {
    {.name = "Cutoff", .min = 0, .max = 127, .get = m_get, .set = m_set},
    {.name = "Reso", .min = 0, .max = 127, .get = m_get, .set = m_set},
    {.name = "E1", .min = 0, .max = 127, .get = m_get, .set = m_set, .target = m_meta_target, .flags = FM1P_META},
};
static uint32_t m_epoch(void) { return 1; }
static int32_t m_knob(int role) { return role == FM1P_E_K1 ? 0 : role == FM1P_E_K2 ? 2 : -1; }
static void m_nop(void) {}
/* silence, or with $FM1_MOCK_TONE set (test_ring.c) a steady 441 Hz triangle that never hits 0: a gap shows as zeros */
static void m_audio(int16_t *s, uint32_t n)
{
    static int tone = -1;
    static uint32_t ph;
    uint32_t i;
    if (tone < 0)
        tone = getenv("FM1_MOCK_TONE") != 0;
    if (!tone) {
        memset(s, 0, n * 4u);
        return;
    }
    for (i = 0; i < n; i++, ph = (ph + 1u) % 100u) {
        int v = ph < 50u ? -7840 + 320 * (int)ph : 7840 - 320 * (int)(ph - 50u);   /* +-160 .. +-7840, never 0 */
        s[2 * i] = s[2 * i + 1] = (int16_t)v;
    }
}
static int m_midi_in(uint32_t p)
{
    static FILE *f;
    if (!f) f = fopen("/tmp/kb/midi.log", "a");
    if (f) { fprintf(f, "%u %08x\n", next_ms, p); fflush(f); }
    return 1;
}
static int m_out(uint32_t *p) { (void)p; return 0; }
static void m_stats(uint32_t *a, uint32_t *b) { if (a) *a = 0; if (b) *b = 0; }
static void m_info(char *b, uint32_t n) { snprintf(b, n, "mock"); }
static int m_halted(void) { return 0; }
static int m_stage(const uint8_t *b, uint32_t n) { (void)b, (void)n; return 1; }
static uint8_t *m_flash(void) { return 0; }
static uint32_t m_dirty(void) { return 0; }
static int m_sync(void) { return 1; }
static const fm1core_t core = {
    .abi_version = FM1CORE_ABI, .id = "mock", .name = "Mock", .version = "0", .source_url = "", .family = "mock",
    .license = "GPL-3.0-only", .flash_size = 0,
    .button_names = {"FX", "KEY", "ENV", "LFO", "EDIT", "GLO", "HOME", "SAVE", "ARP", "SEQ", "PLAY", "REC", "OCT-", "OCT+"},
    .params = mparams, .nparams = 3, .param_epoch = m_epoch, .knob_target = m_knob, .keymap = &km[0][0],
    .panel = &cp, .options = m_options, .init = m_init, .tick = m_tick, .frame = m_nop, .idle = m_nop, .audio = m_audio,
    .midi_in = m_midi_in, .midi_out_take = m_out, .dump = m_nop, .stats = m_stats, .ui_info = m_info, .shutdown = m_nop,
    .halted = m_halted, .flash_stage = m_stage, .flash = m_flash, .flash_dirty = m_dirty, .flash_sync = m_sync,
    .credits = "mock",
};
__attribute__((visibility("default"))) const fm1core_t *fm1core_get(uint32_t abi)
{
    static int once;
    if (!once) once = km_init();
    return abi >= FM1CORE_ABI_MIN && abi <= FM1CORE_ABI ? &core : 0;
}
