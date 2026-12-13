/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Ronald Summers and contributors */
/* The device panel's ports and the shared-memory panel block, with the mock core (mock_core.c):
 *   - a key port holds its key with its velocity, 0 lets go; chords; a key port works with Notes as keys off
 *   - a hold port holds its button as long as it is 1 (the tap ports still tap for 60 ms)
 *   - a button and a key changed in the same run() reach the firmware button first
 *   - the knob ports are wrap-aware (127 -> 0 is one detent on), the PRESETS port turns its knob
 *   - the panel block: magic / version / size, the LEDs through the keymap, PLAY green, the held echo, the firmware's
 *     names, the knob captions, the knob turns, the boots counter, the header's feature bit
 *   ./test_panel ../fm1player.so      exit 1 on a failure */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <dlfcn.h>
#include <lv2/core/lv2.h>
#include <lv2/atom/atom.h>
#include <lv2/urid/urid.h>
#include "../fm1core.h"

#define NPORT 67
enum { P_LEVEL = 3, P_NOTES = 4, P_ENC0 = 5, P_BTN0 = 11, P_PRESETS = 25, P_HOLD0 = 26, P_KEY0 = 40 };
#define PB_OFF (32 + 240 * 240 * 3)

static LV2_URID map_cb(LV2_URID_Map_Handle h, const char *u) { (void)h; return (LV2_URID)(1 + (unsigned char)u[strlen(u) - 1]); }
static int fails;
#define CHECK(c, ...) do { if (c) printf("  ok   "); else { printf("  FAIL "); fails++; } printf(__VA_ARGS__); printf("\n"); } while (0)

static const LV2_Descriptor *d;
static LV2_Handle h;
static float ctl[NPORT], L[128], R[128];
static struct { LV2_Atom_Sequence s; char pad[64]; } midi;
static void run(int periods)
{
    int i;
    for (i = 0; i < periods; i++) {
        midi.s.atom.size = 8, midi.s.atom.type = map_cb(0, LV2_ATOM__Sequence);
        d->run(h, 128), usleep(3000);
    }
}

/* the last line of the mock core's input log: held keys / buttons (matrix bits), taps, velocities */
typedef struct { unsigned ms, keys, buttons, ktap, btap; int vel[27]; int n; } logline_t;
static int read_log(logline_t *out, int max)
{
    FILE *f = fopen("/tmp/kb/panel.log", "r");
    char line[512];
    int n = 0;
    if (!f) return 0;
    while (n < max && fgets(line, sizeof line, f)) {
        logline_t *l = &out[n];
        char *p = line;
        int k, used;
        if (sscanf(p, "%u keys %u buttons %u ktap %u btap %u vel%n", &l->ms, &l->keys, &l->buttons, &l->ktap, &l->btap, &used) < 5)
            continue;
        p += used;
        for (k = 0; k < 27; k++) { l->vel[k] = (int)strtol(p, &p, 10); }
        n++;
    }
    fclose(f);
    return n;
}
static logline_t lg[4096];
static logline_t last_line(void) { int n = read_log(lg, 4096); logline_t z; memset(&z, 0, sizeof z); return n ? lg[n - 1] : z; }

/* The plugin publishes to $FM1_SHM_DIR (default /dev/shm): where /dev/shm isn't writable (a sandboxed
 * build, e.g. pmbootstrap's chroot in CI), the tests use a temporary directory instead */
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
static uint8_t *shm_read(void)
{
    static uint8_t buf[PB_OFF + 512];
    char p[256];
    FILE *f;
    snprintf(p, sizeof p, "%s/fm1player_%d", shm_dir(), (int)getpid());
    if (!(f = fopen(p, "rb"))) return 0;
    memset(buf, 0, sizeof buf);
    if (fread(buf, 1, sizeof buf, f) != sizeof buf) { fclose(f); return 0; }
    fclose(f);
    return buf;
}
static uint32_t u32(const uint8_t *b, int off) { uint32_t v; memcpy(&v, b + off, 4); return v; }
static int32_t i32(const uint8_t *b, int off) { int32_t v; memcpy(&v, b + off, 4); return v; }

int main(int argc, char **argv)
{
    shm_dir_setup();
    void *dl = dlopen(argc > 1 ? argv[1] : "../fm1player.so", RTLD_NOW);
    const LV2_Descriptor *(*get)(uint32_t);
    LV2_URID_Map map = {0, map_cb};
    LV2_Feature fmap = {LV2_URID__map, &map};
    const LV2_Feature *feats[] = {&fmap, 0};
    logline_t l;
    uint8_t *b;
    int i, k;
    if (!dl) { fprintf(stderr, "%s\n", dlerror()); return 2; }
    get = (const LV2_Descriptor * (*)(uint32_t))dlsym(dl, "lv2_descriptor");
    d = get(0);
    if (system("rm -rf /tmp/kb && mkdir -p /tmp/kb/cores /tmp/kb/data && cp ./mock_core.so /tmp/kb/cores/mock.fm1core")) return 2;
    setenv("FM1_DATA", "/tmp/kb/data", 1);
    h = d->instantiate(d, 44100.0, "/tmp/kb", feats);
    if (!h) { puts("FAIL instantiate"); return 1; }
    d->connect_port(h, 0, &midi);
    d->connect_port(h, 1, L);
    d->connect_port(h, 2, R);
    for (i = 3; i < NPORT; i++) {
        ctl[i] = i == P_LEVEL ? 0.7f : ((i >= P_ENC0 && i < P_BTN0) || i == P_PRESETS) ? 64.f : 0.f;
        d->connect_port(h, i, &ctl[i]);
    }
    d->activate(h);
    run(400);                                               /* power-on */

    puts("keys:");
    ctl[P_KEY0 + 7] = 90;                                   /* C4 */
    run(20);
    l = last_line();
    CHECK(l.keys == 1u << 7, "a key port holds its key (keys 0x%x)", l.keys);
    CHECK(l.vel[7] == 90, "with the port's velocity (%d)", l.vel[7]);
    ctl[P_KEY0 + 11] = 30;                                  /* E4: a chord */
    ctl[P_KEY0 + 14] = 127;                                 /* G4 */
    run(20);
    l = last_line();
    CHECK(l.keys == (1u << 7 | 1u << 11 | 1u << 14), "a chord of three ports (keys 0x%x)", l.keys);
    CHECK(l.vel[11] == 30 && l.vel[14] == 127, "each with its own velocity (%d, %d)", l.vel[11], l.vel[14]);
    ctl[P_KEY0 + 7] = 0; ctl[P_KEY0 + 11] = 0; ctl[P_KEY0 + 14] = 0;
    run(20);
    CHECK(last_line().keys == 0, "0 lets go");

    puts("buttons:");
    ctl[P_HOLD0 + FM1P_B_EDIT] = 1;
    run(150);                                               /* ~450 ms, longer than a tap's 60 ms */
    l = last_line();
    CHECK(l.buttons == 1u << (13 - FM1P_B_EDIT), "a hold port keeps EDIT held (matrix 0x%x, by the core's btn_id)", l.buttons);
    b = shm_read();
    CHECK(b && (u32(b, PB_OFF + 60) == 1u << FM1P_B_EDIT), "the panel block echoes EDIT held (0x%x)", b ? u32(b, PB_OFF + 60) : 0);
    ctl[P_HOLD0 + FM1P_B_EDIT] = 0;
    run(20);
    CHECK(last_line().buttons == 0, "released with the port");
    ctl[P_BTN0 + FM1P_B_SAVE] = 1;                          /* a tap port: still a 60 ms press */
    run(20);
    ctl[P_BTN0 + FM1P_B_SAVE] = 0;
    run(60);
    {
        int n = read_log(lg, 4096), on = -1, off = -1;
        for (i = 0; i < n; i++) {
            if (on < 0 && (lg[i].buttons >> (13 - FM1P_B_SAVE) & 1u)) on = (int)lg[i].ms;
            if (on >= 0 && off < 0 && !(lg[i].buttons >> (13 - FM1P_B_SAVE) & 1u)) off = (int)lg[i].ms;
        }
        CHECK(on >= 0 && off - on >= 55 && off - on <= 70, "the tap port taps for 60 ms (%d ms)", off - on);
    }

    puts("order: a button and a key in the same run():");
    if (system("rm -f /tmp/kb/panel.log")) {}
    ctl[P_KEY0 + 1] = 100;                                  /* (the key's port is set first, in the same period) */
    ctl[P_HOLD0 + FM1P_B_FX] = 1;
    run(10);
    {
        int n = read_log(lg, 4096), kfirst = -1, bfirst = -1;
        for (i = 0; i < n; i++) {
            if (bfirst < 0 && lg[i].buttons) bfirst = i;
            if (kfirst < 0 && lg[i].keys) kfirst = i;
        }
        CHECK(bfirst >= 0 && kfirst >= 0 && bfirst <= kfirst, "the button is held no later than the key (lines %d, %d)", bfirst, kfirst);
        CHECK(n > 0 && (lg[0].buttons != 0), "the first change the core sees has the button held");
    }
    ctl[P_KEY0 + 1] = 0; ctl[P_HOLD0 + FM1P_B_FX] = 0;
    run(10);

    puts("knobs:");
    if (system("rm -f /tmp/kb/log")) {}
    ctl[P_ENC0 + 2] = 127;                                  /* Knob 1: 64 -> 127 (+63) */
    run(10);
    ctl[P_ENC0 + 2] = 0;                                    /* 127 -> 0: one more detent, not -127 */
    run(10);
    ctl[P_ENC0 + 2] = 1;
    run(10);
    b = shm_read();
    CHECK(b && i32(b, PB_OFF + 64 + 4 * FM1P_E_K1) == 65, "a knob port turns past its end (K1 turns: %d, want 65)", b ? i32(b, PB_OFF + 64 + 4 * FM1P_E_K1) : -999);
    ctl[P_ENC0 + 2] = 127;                                  /* back across: 1 -> 127 is -2 */
    run(10);
    b = shm_read();
    CHECK(b && i32(b, PB_OFF + 64 + 4 * FM1P_E_K1) == 63, "and back the short way (%d, want 63)", b ? i32(b, PB_OFF + 64 + 4 * FM1P_E_K1) : -999);
    ctl[P_PRESETS] = 66;
    run(30);
    b = shm_read();
    CHECK(b && i32(b, PB_OFF + 64 + 4 * FM1P_E_PRESETS) == 2, "the PRESETS port turns PRESETS (%d)", b ? i32(b, PB_OFF + 64 + 4 * FM1P_E_PRESETS) : -999);

    puts("panel block:");
    ctl[P_KEY0 + 26] = 50;
    run(20);
    b = shm_read();
    CHECK(b != 0, "shared memory readable");
    if (b) {
        int ok = 1;
        CHECK(u32(b, 0) == 0x31504D46u && u32(b, 4) == 1 && (u32(b, 20) & 1u), "the header: FMP1 version 1, feature bit 0 set");
        CHECK(u32(b, PB_OFF) == 0x42504D46u && u32(b, PB_OFF + 4) == 1 && u32(b, PB_OFF + 8) == 512, "the block: FMPB version 1, 512 bytes");
        for (k = 0; k < 27; k++) {                          /* mock keymap: key k is id 14 + k at the (k + 14)th switch */
            int sw = 14 + k, r = 1 + sw / FM1P_NCOL, c = sw % FM1P_NCOL;
            if (b[PB_OFF + 12 + k] != 1 + 4 * c + (r - 1)) ok = 0;
        }
        CHECK(ok, "every key's LED through the keymap");
        ok = 1;
        for (i = 0; i < FM1P_NB; i++) {                     /* button label i is matrix 13 - i, at switch 13 - i */
            int sw = 13 - i, r = 1 + sw / FM1P_NCOL, c = sw % FM1P_NCOL;
            if (b[PB_OFF + 39 + i] != 1 + 4 * c + (r - 1)) ok = 0;
        }
        CHECK(ok, "every button's LED, in label order");
        CHECK(b[PB_OFF + 53] == 77, "PLAY green (%d)", b[PB_OFF + 53]);
        CHECK((b[PB_OFF + 54] & 1u) && !(b[PB_OFF + 54] & 2u), "flags: running, not halted (0x%x)", b[PB_OFF + 54]);
        CHECK(u32(b, PB_OFF + 56) == 1u << 26, "keys held echo (0x%x)", u32(b, PB_OFF + 56));
        CHECK(!strcmp((char *)b + PB_OFF + 100, "mock") && !strcmp((char *)b + PB_OFF + 132, "Mock"), "firmware id and name");
        CHECK(!strcmp((char *)b + PB_OFF + 164 + 12 * FM1P_B_SEL, "KEY"), "the firmware's button names ('%s' on SEL)", (char *)b + PB_OFF + 164 + 12 * FM1P_B_SEL);
        CHECK(!strcmp((char *)b + PB_OFF + 332 + 20 * FM1P_E_K1, "Cutoff") && !strcmp((char *)b + PB_OFF + 332 + 20 * FM1P_E_K2, "Reso")
              && !b[PB_OFF + 332 + 20 * FM1P_E_SELECT], "knob captions (K1 '%s', K2 '%s' through its meta entry, SELECT none)",
              (char *)b + PB_OFF + 332 + 20 * FM1P_E_K1, (char *)b + PB_OFF + 332 + 20 * FM1P_E_K2);
        CHECK(i32(b, PB_OFF + 92) == 716, "master (%d)", i32(b, PB_OFF + 92));
        CHECK(u32(b, PB_OFF + 492) >= 1, "boots counted (%u)", u32(b, PB_OFF + 492));
        CHECK(!(u32(b, 8) & 1u), "seq even (not mid-write)");
    }
    ctl[P_KEY0 + 26] = 0;
    {   /* an LED change alone publishes: the echo of a key moves the block with the screen unchanged */
        uint32_t s0, s1;
        run(10);
        b = shm_read(); s0 = b ? u32(b, 8) : 0;
        ctl[P_KEY0 + 3] = 64;
        run(10);
        b = shm_read(); s1 = b ? u32(b, 8) : 0;
        CHECK(s1 != s0 && b && u32(b, PB_OFF + 56) == 1u << 3, "a panel change publishes with the screen unchanged (seq %u -> %u)", s0, s1);
        ctl[P_KEY0 + 3] = 0;
        run(10);
    }
    d->deactivate(h);
    d->cleanup(h);
    printf("%s\n", fails ? "FAILED" : "all panel checks passed");
    return fails ? 1 : 0;
}
