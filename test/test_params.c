/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Ronald Summers and contributors */
/* The Felucca URI's parameter ports (fm1params.h) with the real core (../cores/felucca.fm1core):
 *   - every slot: a value written to its port is the firmware's (its <sym>_val), the META slots within their range
 *   - read-back: a patch change (the LV2 state, as a preset) moves the values and relabels E1..E8 (names, ranges in the
 *     shm params block, <sym>_min / _max); a knob turned on the panel moves the parameter it shows
 *   - the Part selector: the part entries read and write the selected part
 *   - the LV2 state keeps the values (#params) and brings them back
 *   ./test_params ../fm1player.so ../cores/felucca.fm1core [low]   exit 1 on a failure, 77 without the core
 *   (low: with Latency = Low, the core in run()) */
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
#include <lv2/state/state.h>

#define NPANEL 69                                        /* the generic plugin's ports (midi, out L/R, 66 controls) */
#define P_LATENCY 68                                     /* Latency: 0 Safe, 1 Low */
#define NMAX 400
#define PB_OFF (32 + 240 * 240 * 3)
#define PP_OFF (PB_OFF + 512)

/* ---- a real URID map */
static char uris[64][128];
static int nuris;
static LV2_URID map_cb(LV2_URID_Map_Handle h, const char *u)
{
    (void)h;
    for (int i = 0; i < nuris; i++)
        if (!strcmp(uris[i], u))
            return (LV2_URID)(i + 1);
    snprintf(uris[nuris], sizeof uris[0], "%s", u);
    return (LV2_URID)++nuris;
}
static int fails;
#define CHECK(c, ...) do { if (c) printf("  ok   "); else { printf("  FAIL "); fails++; } printf(__VA_ARGS__); printf("\n"); } while (0)

typedef struct { int port, meta, min, max, def; char sym[40], name[40]; } slot_t;
static slot_t sl[200];
static int ns;
static const LV2_Descriptor *d;
static LV2_Handle h;
static float port[NMAX], L[128], R[128];
static struct { LV2_Atom_Sequence s; char pad[64]; } midi;

static void run(int periods)
{
    for (int i = 0; i < periods; i++) {
        midi.s.atom.size = 8, midi.s.atom.type = map_cb(0, LV2_ATOM__Sequence);
        d->run(h, 128), usleep(3000);
    }
}
/* $FM1_SHM_DIR, else /dev/shm; where /dev/shm isn't writable (a sandboxed build), a temporary directory (as test_panel) */
static const char *shm_dir(void) { const char *e = getenv("FM1_SHM_DIR"); return e && *e ? e : "/dev/shm"; }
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
    if (access(shm_dir(), W_OK) == 0 || !mkdtemp(shm_tmp))
        return;
    setenv("FM1_SHM_DIR", shm_tmp, 1);
    atexit(shm_dir_cleanup);
    printf("  note /dev/shm isn't writable: the screen goes to %s\n", shm_tmp);
}
static uint8_t shm[PP_OFF + 16384];
static int shm_read(void)
{
    char p[256];
    FILE *f;
    size_t n;
    snprintf(p, sizeof p, "%s/fm1player_%d", shm_dir(), (int)getpid());
    if (!(f = fopen(p, "rb")))
        return 0;
    n = fread(shm, 1, sizeof shm, f);
    fclose(f);
    return n == sizeof shm;
}
static uint32_t u32(const uint8_t *b, uint32_t o) { uint32_t v; memcpy(&v, b + o, 4); return v; }
static int32_t i32(const uint8_t *b, uint32_t o) { int32_t v; memcpy(&v, b + o, 4); return v; }
static int find(const char *sym) { for (int i = 0; i < ns; i++) if (!strcmp(sl[i].sym, sym)) return i; return -1; }
static int val(int s) { return (int)port[sl[s].port + 1]; }
/* the META slot's record in the params block: name, min, max */
static const char *meta_name(int s, int *mn, int *mx)
{
    for (int m = 0; m < 8; m++) {
        uint32_t o = PP_OFF + 32 + 160 * 64 + (uint32_t)m * 328;
        if ((shm[o] | shm[o + 1] << 8) == s) {
            *mn = i32(shm, o + 4), *mx = i32(shm, o + 8);
            return (const char *)shm + o + 12;
        }
    }
    return "";
}
static const char *slot_text(int s) { return (const char *)shm + PP_OFF + 32 + (uint32_t)s * 64 + 4 + 32; }
/* run until v(s) == want, at most sec seconds: 1 if reached */
static int settle(int s, int want, double sec)
{
    for (int i = 0; i < (int)(sec / 0.003); i++) {
        run(1);
        if (val(s) == want)
            return 1;
    }
    return 0;
}

/* ---- the LV2 state */
static char st_params[8192], st_fw[64];
static int32_t st_patch = -1;
static int has_params;
static LV2_State_Status st_store(LV2_State_Handle sh, uint32_t key, const void *v, size_t sz, uint32_t type, uint32_t fl)
{
    (void)sh, (void)type, (void)fl;
    if (key == map_cb(0, "urn:fm1player:lv2#params"))
        snprintf(st_params, sizeof st_params, "%.*s", (int)sz, (const char *)v), has_params = 1;
    else if (key == map_cb(0, "urn:fm1player:lv2#firmware_id"))
        snprintf(st_fw, sizeof st_fw, "%s", (const char *)v);
    else if (key == map_cb(0, "urn:fm1player:lv2#patch"))
        memcpy(&st_patch, v, 4);
    return LV2_STATE_SUCCESS;
}
static const void *st_get(LV2_State_Handle sh, uint32_t key, size_t *size, uint32_t *type, uint32_t *flags)
{
    (void)sh, (void)flags;
    if (key == map_cb(0, "urn:fm1player:lv2#params") && has_params) {
        *size = strlen(st_params) + 1, *type = map_cb(0, LV2_ATOM__String);
        return st_params;
    }
    if (key == map_cb(0, "urn:fm1player:lv2#firmware_id") && st_fw[0]) {
        *size = strlen(st_fw) + 1, *type = map_cb(0, LV2_ATOM__String);
        return st_fw;
    }
    if (key == map_cb(0, "urn:fm1player:lv2#patch") && st_patch >= 0) {
        *size = 4, *type = map_cb(0, LV2_ATOM__Int);
        return &st_patch;
    }
    return 0;
}

int main(int argc, char **argv)
{
    const char *so = argc > 1 ? argv[1] : "../fm1player.so", *core = argc > 2 ? argv[2] : "../cores/felucca.fm1core";
    void *dl;
    const LV2_Descriptor *(*get)(uint32_t);
    int (*describe)(const char *, char *, uint32_t);
    LV2_URID_Map map = {0, map_cb};
    LV2_Feature fmap = {LV2_URID__map, &map};
    const LV2_Feature *feats[] = {&fmap, 0};
    const LV2_State_Interface *si;
    static char buf[1 << 17], cmd[1024];
    char *line;
    int i, s, nports, bad, part, level, e1, k1_slot = -1, low = argc > 3 && !strcmp(argv[3], "low");
    if (access(core, R_OK)) {
        printf("  skip: no %s (sh build.sh felucca)\n", core);
        return 77;
    }
    if (!(dl = dlopen(so, RTLD_NOW))) return 2;
    get = (const LV2_Descriptor * (*)(uint32_t))dlsym(dl, "lv2_descriptor");
    describe = (int (*)(const char *, char *, uint32_t))dlsym(dl, "fm1player_params_describe");
    d = get(1);
    CHECK(d && !strcmp(d->URI, "urn:fm1player:felucca"), "descriptor 1 is urn:fm1player:felucca");
    CHECK(describe && describe(core, buf, sizeof buf) > 0, "fm1player_params_describe() lists the slots");
    if (!d || !describe) return 1;
    for (line = strtok(buf, "\n"); line && ns < 200; line = strtok(0, "\n")) {
        slot_t *t = &sl[ns];
        if (sscanf(line, "%d\t%39[^\t]\t%d\t%39[^\t]\t%d\t%d\t%d", &t->port, t->sym, &t->meta, t->name, &t->min, &t->max, &t->def) == 7)
            ns++;
    }
    nports = sl[ns - 1].port + (sl[ns - 1].meta ? 4 : 2);
    printf("  (Latency %s)\n", low ? "Low" : "Safe");
    CHECK(ns > 50 && sl[0].port == NPANEL && !strcmp(sl[0].sym, "p_part"), "%d slots from port %d, the Part first, %d ports", ns, sl[0].port, nports);

    snprintf(cmd, sizeof cmd, "rm -rf /tmp/fpp && mkdir -p /tmp/fpp/cores /tmp/fpp/data && cp %s /tmp/fpp/cores/felucca.fm1core", core);
    if (system(cmd)) return 2;
    setenv("FM1_DATA", "/tmp/fpp/data", 1);
    shm_dir_setup();
    h = d->instantiate(d, 44100.0, "/tmp/fpp", feats);
    if (!h) { puts("FAIL instantiate"); return 1; }
    d->connect_port(h, 0, &midi);
    d->connect_port(h, 1, L);
    d->connect_port(h, 2, R);
    for (i = 3; i < nports; i++) {
        port[i] = i == 3 ? 0.7f : i >= 5 && i <= 10 ? 64.f : i == 25 ? 64.f : i == P_LATENCY ? (float)low : 0.f;
        d->connect_port(h, (uint32_t)i, &port[i]);
    }
    for (s = 0; s < ns; s++)
        port[sl[s].port] = (float)sl[s].def;
    d->activate(h);
    for (i = 0; i < 1500 && !(shm_read() && u32(shm, PP_OFF + 28) == 1); i++)   /* the firmware comes up */
        run(1);
    run(100);
    CHECK(shm_read() && u32(shm, PP_OFF) == 0x52504D46u && (u32(shm, 20) & 2), "the params block (FMPR, header bit 1)");
    CHECK(u32(shm, PP_OFF + 28) == 1 && (int)u32(shm, PP_OFF + 16) == ns, "ready, %d slots in the block", (int)u32(shm, PP_OFF + 16));
    CHECK(!strcmp((const char *)shm + PP_OFF + 32 + 4, "p_part"), "slot 0's symbol in the block");
    part = find("p_part"), level = find("p_level"), e1 = find("p_e1");

    /* ---- every slot: write a value, read it back */
    bad = 0;
    for (s = 0; s < ns; s++) {
        int lo = sl[s].min, hi = sl[s].max, cur = val(s), v;
        if (s == part || !strcmp(sl[s].sym, "p_tempo"))
            continue;                                    /* (the part: below; the tempo: the clock's) */
        if (sl[s].meta) {
            int mn, mx;
            meta_name(s, &mn, &mx);
            lo = mn, hi = mx;
            if (hi <= lo)
                continue;                                /* (an empty column) */
        }
        v = cur != lo + (hi - lo) / 3 ? lo + (hi - lo) / 3 : hi;
        port[sl[s].port] = (float)v;
        if (!settle(s, v, 0.6)) {
            printf("  FAIL %s: wrote %d, reads %d (%s)\n", sl[s].sym, v, val(s), slot_text(s));
            bad++;
        }
    }
    CHECK(!bad, "every slot's value written through its port is the firmware's (%d slots, %d wrong)", ns - 2, bad);
    {   /* the value texts (Low: made by the worker): every slot has one, and it follows a written value */
        int empty = 0, lv = val(level), nv = lv != 50 ? 50 : 51;
        char was[32];
        run(40);
        shm_read();
        for (s = 0; s < ns; s++)
            empty += !slot_text(s)[0] && !sl[s].meta;
        snprintf(was, sizeof was, "%s", slot_text(level));
        port[sl[level].port] = (float)nv;
        settle(level, nv, 0.6);
        run(40);
        shm_read();
        CHECK(!empty && strcmp(was, slot_text(level)), "every slot has a value text (%d empty); p_level's follows: '%s' -> '%s'",
              empty, was, slot_text(level));
    }
    port[find("p_tempo")] = 0;                           /* (untouched) */

    /* ---- the Part selector */
    {
        int lv0 = val(level), lv1;
        port[sl[part].port] = 1;
        CHECK(settle(part, 1, 0.6), "Part -> 2");
        run(20);
        lv1 = val(level);
        port[sl[level].port] = (float)(lv1 != 33 ? 33 : 34);
        CHECK(settle(level, lv1 != 33 ? 33 : 34, 0.6), "part 2's level written (%d)", val(level));
        port[sl[part].port] = 0;
        CHECK(settle(part, 0, 0.6) && settle(level, lv0, 0.3), "back to part 1: its own level (%d)", val(level));
        port[sl[part].port] = 1;
        CHECK(settle(part, 1, 0.6) && settle(level, lv1 != 33 ? 33 : 34, 0.3), "part 2 kept its level (%d)", val(level));
    }

    /* ---- the LV2 state keeps the values */
    si = (const LV2_State_Interface *)d->extension_data(LV2_STATE__interface);
    CHECK(si != 0, "state interface");
    if (!si) return 1;
    si->save(h, st_store, 0, 0, 0);
    CHECK(has_params && strstr(st_params, "p_part=1\n") && strstr(st_params, "p_level="), "#params in the state (p_part=1, p_level=..)");
    {
        int keep = val(level), other = keep != 50 ? 50 : 51;
        port[sl[level].port] = (float)other;
        settle(level, other, 0.6);
        port[sl[part].port] = 0;
        settle(part, 0, 0.6);
        si->restore(h, st_get, 0, 0, 0);
        CHECK(settle(part, 1, 1.5) && settle(level, keep, 1.5), "the state brings back part 2 and its level (%d)", val(level));
    }

    /* ---- a patch change (a preset: no #params) relabels E1..E8 and moves the values */
    {
        int mn1, mx1, changed = 0, relabelled = 0;
        char n0[8][24], n1[24];
        int r0[8][2], before[200];
        shm_read();
        for (s = 0; s < 8; s++)
            snprintf(n0[s], sizeof n0[s], "%s", meta_name(e1 + s, &r0[s][0], &r0[s][1]));
        for (s = 0; s < ns; s++) before[s] = val(s);
        has_params = 0;
        st_patch = 8;                                    /* FM6 TINE EP (gen_ttl.py: Felucca's patch list) */
        snprintf(st_fw, sizeof st_fw, "felucca");
        port[sl[part].port] = 0;
        settle(part, 0, 0.6);
        si->restore(h, st_get, 0, 0, 0);
        run(800);
        shm_read();
        for (s = 0; s < 8; s++) {
            snprintf(n1, sizeof n1, "%s", meta_name(e1 + s, &mn1, &mx1));
            if (strcmp(n0[s], n1) || mn1 != r0[s][0] || mx1 != r0[s][1]) {
                printf("       E%d: '%s' %d..%d -> '%s' %d..%d\n", s + 1, n0[s], r0[s][0], r0[s][1], n1, mn1, mx1);
                relabelled++;
            }
        }
        meta_name(e1, &mn1, &mx1);
        for (s = 0; s < ns; s++) changed += val(s) != before[s];
        CHECK(relabelled >= 2, "E1..E8 relabelled by the patch change (%d of them)", relabelled);
        {   /* an engine slot with value names: its text is the name of its value under the new engine */
            int named = 0, wrong = 0;
            for (int m = 0; m < 8; m++) {
                uint32_t o = PP_OFF + 32 + 160 * 64 + (uint32_t)m * 328;
                int sidx = shm[o] | shm[o + 1] << 8, nn = shm[o + 3], lo = i32(shm, o + 4), v = val(sidx);
                if (!nn || v < lo || v - lo >= nn)
                    continue;
                named++;
                if (strcmp(slot_text(sidx), (const char *)shm + o + 36 + 12 * (v - lo))) {
                    printf("       %s = %d: text '%s', name '%s'\n", sl[sidx].sym, v, slot_text(sidx), (const char *)shm + o + 36 + 12 * (v - lo));
                    wrong++;
                }
            }
            CHECK(!wrong, "the engine slots' value texts follow the new engine (%d with names)", named);
        }
        CHECK((int)port[sl[e1].port + 2] == mn1 && (int)port[sl[e1].port + 3] == mx1 && mx1 > mn1,
              "p_e1_min / _max follow (%d..%d)", (int)port[sl[e1].port + 2], (int)port[sl[e1].port + 3]);
        CHECK(changed >= 8, "the patch change moved %d values (read back)", changed);
    }

    /* ---- a knob turned on the panel: the parameter it shows moves */
    {
        const char *cap;
        int before, k1 = 7;                              /* the k1 port (KNOB1) */
        shm_read();
        cap = (const char *)shm + PB_OFF + 332 + 20 * 3; /* knob_caption[FM1P_E_K1] */
        for (s = 0; s < ns && k1_slot < 0; s++) {
            int mn, mx;
            if (!strcmp(sl[s].name, cap) || (sl[s].meta && !strcmp(meta_name(s, &mn, &mx), cap)))
                k1_slot = s;
        }
        CHECK(k1_slot >= 0, "KNOB1 shows '%s', a slot (%s)", cap, k1_slot >= 0 ? sl[k1_slot].sym : "-");
        if (k1_slot >= 0) {
            before = val(k1_slot);
            port[k1] += 4.f;
            run(100);
            CHECK(val(k1_slot) != before, "KNOB1 turned: %s %d -> %d", sl[k1_slot].sym, before, val(k1_slot));
        }
    }
    d->deactivate(h);
    d->cleanup(h);
    printf(fails ? "FAILED\n" : "all parameter checks passed\n");
    return fails ? 1 : 0;
}
