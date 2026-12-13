/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Ronald Summers and contributors */
/* Does a real firmware follow the clock the plugin sends? Loads one core (no plugin: the device clock as fm1player_lv2.c
 * runs it, one ms at a time), sends it what Clock = Transport sends (Felucca / FMini: the CLK = USB SysEx first), Start and
 * 24-ppqn pulses at 120 BPM, then 150 BPM, then Stop, and reports what the firmware shows: its "Tempo" parameter if it
 * has one (Felucca: G_BPM, which its clock follower overwrites with the measured tempo), and screenshots
 * (out/clk_<id>_<t>.ppm).
 *   cc -O2 -I.. -o core_clock core_clock.c -ldl && ./core_clock ../cores/felucca.fm1core [boot_ms]
 * Not part of make test (it needs the built cores). */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <dlfcn.h>
#include <sys/stat.h>
#include "../fm1core.h"

static const fm1core_t *c;
static uint32_t ms, frames, last_frame;
static void run_ms(void)
{
    int16_t blk[FM1P_BLOCK * 2];
    c->tick(ms);
    if (ms == 0 || ms - last_frame >= 15u) { last_frame = ms; c->frame(); } else c->idle();
    while (frames + FM1P_BLOCK <= (uint64_t)ms * FM1P_FS / 1000u) { c->audio(blk, FM1P_BLOCK); frames += FM1P_BLOCK; }
    ms++;
}
static void shot(const char *tag)
{
    char p[128];
    FILE *f;
    int i;
    snprintf(p, sizeof p, "out/clk_%s_%s.ppm", c->id, tag);
    if (!(f = fopen(p, "wb"))) return;
    fprintf(f, "P6 240 240 255\n");
    for (i = 0; i < 240 * 240; i++) {
        uint16_t v = (uint16_t)((c->panel->lcd[i] >> 8) | (c->panel->lcd[i] << 8));
        uint8_t rgb[3] = {(uint8_t)((v >> 11) << 3), (uint8_t)(((v >> 5) & 63) << 2), (uint8_t)((v & 31) << 3)};
        fwrite(rgb, 1, 3, f);
    }
    fclose(f);
}
static int tempo_param(void)
{
    uint32_t i;
    for (i = 0; c->params && i < c->nparams; i++)
        if (c->params[i].name && !strcmp(c->params[i].name, "Tempo") && c->params[i].get) return (int)i;
    return -1;
}
/* Felucca / FMini: G_BPM (global 0) through the editor SysEx (ED_GET = 2; the reply F0 7D 46 4C 02 01 00 lo hi F7, the
 * value + 8192), for FMini, which has no parameter map; -1: no reply */
static int ed_bpm(void)
{
    uint8_t b[4096];
    uint32_t pkt, n = 0, i;
    int v = -1;
    while (c->midi_out_take && c->midi_out_take(&pkt)) {}  /* (what came before) */
    c->midi_in(0x04u | 0xF0u << 8 | 0x7Du << 16 | 0x46u << 24);
    c->midi_in(0x04u | 0x4Cu << 8 | 0x02u << 16 | 0x01u << 24);
    c->midi_in(0x06u | 0x00u << 8 | 0xF7u << 16);
    for (i = 0; i < 20; i++) run_ms();
    while (c->midi_out_take && c->midi_out_take(&pkt) && n + 3 < sizeof b) {
        uint32_t cin = pkt & 15u, k, len = cin == 4 || cin == 7 ? 3 : cin == 6 ? 2 : cin == 5 ? 1 : 0;
        for (k = 0; k < len; k++) b[n++] = (uint8_t)(pkt >> (8 + 8 * k));
    }
    for (i = 0; i + 9 < n + 1; i++)
        if (b[i] == 0xF0 && b[i + 1] == 0x7D && b[i + 4] == 2 && b[i + 5] == 1 && b[i + 6] == 0)
            v = (b[i + 7] | b[i + 8] << 7) - 8192;
    return v;
}
static void rt(uint8_t st) { c->midi_in(0x0Fu | (uint32_t)st << 8); }
/* the pulses at bpm for dur ms (pulse k at t0 + k * 2500 / bpm ms, rounded as the plugin's timed queue places them) */
static void roll(double bpm, uint32_t dur, double *k)
{
    uint32_t end = ms + dur;
    double t0 = ms - *k * 2500.0 / bpm;
    while (ms < end) {
        while (t0 + *k * 2500.0 / bpm <= ms) { rt(0xF8); *k += 1; }
        run_ms();
    }
}
int main(int argc, char **argv)
{
    void *dl = dlopen(argc > 1 ? argv[1] : "../cores/felucca.fm1core", RTLD_NOW | RTLD_LOCAL);
    uint32_t boot = argc > 2 ? (uint32_t)atoi(argv[2]) : 3500u;
    fm1core_get_fn get;
    double k = 0;
    int tp;
    if (!dl) { fprintf(stderr, "%s\n", dlerror()); return 2; }
    get = (fm1core_get_fn)dlsym(dl, FM1CORE_SYMBOL);
    if (!get || !(c = get(FM1CORE_ABI))) { fprintf(stderr, "not a core\n"); return 2; }
    mkdir("out", 0755);
    c->flash_stage(0, 0);
    c->options(FM1CORE_FLASH_STAGED, 0, 0, 1);
    if (c->boot_options) c->boot_options(-1, 0, -1);
    c->panel->ready = 2;
    c->panel->master = 716;
    c->init(0);
    tp = tempo_param();
    while (ms < boot) run_ms();
    printf("%s: booted, Tempo param %s%d\n", c->id, tp < 0 ? "(none) " : "", tp < 0 ? 0 : c->params[tp].get());
    if ((!strcmp(c->id, "felucca") || !strcmp(c->id, "fmini")) && !getenv("NO_SYSEX")) {   /* CLK = USB, as the plugin sends it (NO_SYSEX=1: not) */
        c->midi_in(0x04u | 0xF0u << 8 | 0x7Du << 16 | 0x46u << 24);
        c->midi_in(0x04u | 0x4Cu << 8 | 0x03u << 16 | 0x01u << 24);
        c->midi_in(0x04u | 0x02u << 8 | 0x01u << 16 | 0x40u << 24);
        c->midi_in(0x05u | 0xF7u << 8);
        puts("  sent CLK = USB (editor SysEx)");
    }
    roll(120, 1000, &k);                                    /* pulses while stopped */
    shot("0_stopped");
    k = 0;
    rt(0xFA);                                               /* Start, pulse 0 */
    roll(120, 4000, &k);
    printf("  120 BPM, 4 s rolling: Tempo %d, G_BPM by SysEx %d\n", tp < 0 ? -1 : c->params[tp].get(), ed_bpm());
    shot("1_120");
    roll(150, 4000, &k);
    printf("  150 BPM, 4 s more: Tempo %d, G_BPM by SysEx %d\n", tp < 0 ? -1 : c->params[tp].get(), ed_bpm());
    shot("2_150");
    rt(0xFC);
    roll(150, 1000, &k);
    shot("3_stopped");
    {
        uint32_t pkt, n = 0;
        while (c->midi_out_take && c->midi_out_take(&pkt) && n < 1000) n++;
        printf("  (%u packets out)\n", n);
    }
    if (c->shutdown) c->shutdown();
    return 0;
}
