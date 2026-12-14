/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Ronald Summers and contributors */
/* FM1Player's firmware parameters: a core's Tier 2 parameter map (fm1core.h fm1param_t) as LV2 control ports, for
 * the plugin URIs of one firmware (FP_URI_FELUCCA: Felucca). NOT A TRANSLATION UNIT OF ITS OWN: fm1player_lv2.c
 * includes it after its queue, worker and shared memory code.
 *
 * THE SLOTS: the map's entries a host gets a port for, every entry that isn't FM1P_HIDDEN, in the map's order, with
 * one exception: an entry named "Part" (the selected part, whose entries the others read and write) comes first, so
 * a host that writes the ports in their order selects the part before its values. fpp_build() computes them from the
 * core's descriptor; gen_ttl.py gets the same list from fm1player_params_describe() (below), so the TTL and the
 * plugin can't disagree.
 *
 * THE PORTS of a slot, from FP_NPORT on, slot after slot:
 *   <sym>          input, the parameter's range (an enumeration: scale points): a change is written to the firmware
 *   <sym>_val      output, the firmware's value now (read every device frame): zynthian's controller follows it
 *                  (zynthian-ui's "value followers"); before the firmware is up, the input's value
 *   <sym>_min, _max  (FM1P_META entries only: Felucca's E1..E8, whose meaning is the selected part's engine's)
 *                  outputs, the range now (min == max: none yet)
 * SYMBOLS: "p_" + the entry's name in lower case, every run of other characters one "_" ("Env>Filter" ->
 * "p_env_filter", "Mod 1 Source" -> "p_mod_1_source"); a META entry is "p_e<k>", k counting the map's META entries
 * from 1 (their names are rewritten per engine: "E5 CUT"). Firmware maps keep their entries' names (plugin states and
 * host automation map by them), so the symbols stay as the map grows. A name taken already gets "_2", "_3", ..
 *
 * WRITES: a port's change is queued with its event time (fp_push, K_PARAM) and the clock thread writes it with the
 * entry's set() at that device ms, as a panel turn would. While the firmware boots or the patch (the Presets knob,
 * the LV2 state) is still being reached, writes wait (latest per slot, in arrival order) and go in once it has
 * settled: a patch load would overwrite them.
 * READ-BACK: every device frame (15 ms) the clock thread reads each slot's get(); after param_epoch() moved, the
 * META entries' descriptors (target(), name, range, names) again.
 * THE LV2 STATE keeps the slots' values (#params: "sym=value" lines; the patch reached first, then these, the Part
 * first): a snapshot brings back what the ports showed.
 * THE SHARED MEMORY: a params block after the panel block (header word 5 bit 1), for the widget: each slot's symbol,
 * value and the firmware's value text, the META slots' names, ranges and value names (ZYNTHIAN-DEVELOPERS.md). */

#define FP_URI_FELUCCA "urn:fm1player:felucca"
static int fp_core_index(const char *id);
#define FPP_MAX 160                                      /* slots at most */
#define FPP_META_MAX 8
#define FPP_SYM 32
#define FPP_META_LO (-64)                                /* a META slot's port range (the engines' descriptors: -24..127) */
#define FPP_META_HI 127

typedef struct { int16_t entry; uint8_t meta; char sym[FPP_SYM]; } fpp_slot_t;
static fpp_slot_t fpp_slot[FPP_MAX];
static uint32_t fpp_port[FPP_MAX];                       /* the slot's input port */
static uint32_t fpp_nports;
static int fpp_fixed = -1;                               /* the firmware this URI plays (fp_core_id index), -1: any */
static char fpp_fixed_id[64];

/* ---- the slots of a map (also for gen_ttl.py) */
static void fpp_symbol(const char *name, char *out, size_t n)
{
    size_t o = 0;
    int us = 0;
    snprintf(out, n, "p_");
    o = 2;
    for (; name && *name && o + 1 < n; name++) {
        char ch = *name;
        if (ch >= 'A' && ch <= 'Z')
            ch = (char)(ch - 'A' + 'a');
        if ((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9')) {
            if (us && o > 2 && o + 2 < n)
                out[o++] = '_';
            out[o++] = ch;
            us = 0;
        } else {
            us = 1;
        }
    }
    out[o] = 0;
}
static int fpp_is_part(const fm1param_t *p)
{
    return p->name && !strcasecmp(p->name, "Part") && !(p->flags & (FM1P_META | FM1P_HIDDEN));
}
/* slots[] from the descriptor: returns their count */
static int fpp_build(const fm1core_t *c, fpp_slot_t *slots, int max)
{
    int n = 0, pass, k = 0;
    uint32_t i;
    if (!c || !c->params)
        return 0;
    for (pass = 0; pass < 2; pass++)
        for (i = 0; i < c->nparams && n < max; i++) {
            const fm1param_t *p = &c->params[i];
            if (p->flags & FM1P_HIDDEN || (pass == 0) != fpp_is_part(p))
                continue;
            slots[n].entry = (int16_t)i;
            slots[n].meta = (p->flags & FM1P_META) ? 1 : 0;
            if (slots[n].meta)
                snprintf(slots[n].sym, sizeof slots[n].sym, "p_e%d", ++k);
            else
                fpp_symbol(p->name, slots[n].sym, sizeof slots[n].sym);
            {                                              /* (a name taken: _2, _3 ..) */
                char base[FPP_SYM];
                int dup = 1;
                snprintf(base, sizeof base, "%.24s", slots[n].sym);
                for (int j = 0; j < n; j++)
                    if (!strcmp(slots[j].sym, slots[n].sym)) {
                        snprintf(slots[n].sym, sizeof slots[n].sym, "%s_%d", base, ++dup);
                        j = -1;
                    }
            }
            n++;
        }
    return n;
}
static const fm1core_t *fpp_peek(const char *file, void **dl)
{
    fm1core_get_fn get;
    const fm1core_t *c;
    *dl = dlopen(file, RTLD_NOW | RTLD_LOCAL);
    if (!*dl)
        return 0;
    get = (fm1core_get_fn)dlsym(*dl, FM1CORE_SYMBOL);
    c = get ? get(FM1CORE_ABI) : 0;
    if (!c && get)
        c = get(FM1CORE_ABI_MIN);
    return c;
}
static void fpp_layout(void)
{
    uint32_t p = FP_NPORT;
    for (int s = 0; s < fpp_n; s++) {
        fpp_port[s] = p;
        p += fpp_slot[s].meta ? 4u : 2u;
    }
    fpp_nports = p;
}

/* ---- the shared state: clock thread -> run() and the state save */
static int32_t fpp_val[FPP_MAX], fpp_min[FPP_MAX], fpp_max[FPP_MAX];
static volatile int fpp_ready;                           /* the values above are the firmware's */
/* the LV2 state's values for the clock thread: fpp_st_* written, then fpp_st_gen moved */
static int32_t fpp_st_val[FPP_MAX];
static uint8_t fpp_st_has[FPP_MAX];
static volatile uint32_t fpp_st_gen;

/* ---- the clock thread's side */
static int32_t fpp_pend_val[FPP_MAX];
static uint32_t fpp_pend_seq[FPP_MAX], fpp_seq;         /* 0: nothing waits */
static uint32_t fpp_st_seen, fpp_epoch_seen, fpp_quiet_until;
static int fpp_have_epoch, fpp_last_preset = -1;
/* the shared memory's params block */
#define SHM_PP_OFF (SHM_PB_OFF + SHM_PB_SIZE)
#define SHM_PP_MAGIC 0x52504D46u                         /* "FMPR" */
#define SHM_PP_SLOT0 32u
#define SHM_PP_SLOTSZ 64u
#define SHM_PP_META0 (SHM_PP_SLOT0 + FPP_MAX * SHM_PP_SLOTSZ)
#define SHM_PP_METASZ 328u
typedef struct { int32_t value; char sym[FPP_SYM]; char text[28]; } fpp_shm_slot_t;
typedef struct {
    uint16_t slot;
    uint8_t flags, nnames;                               /* bit 0: an enumeration (names) */
    int32_t min, max;
    char name[24];
    char names[24][12];
} fpp_shm_meta_t;
_Static_assert(sizeof(fpp_shm_slot_t) == SHM_PP_SLOTSZ && sizeof(fpp_shm_meta_t) <= SHM_PP_METASZ, "params block");
_Static_assert(SHM_PP_META0 + FPP_META_MAX * SHM_PP_METASZ <= SHM_PP_SIZE, "params block");
static uint32_t fpp_label_epoch;

static const fm1param_t *fpp_entry(const fm1core_t *c, int s)   /* a slot's entry, a META one's target */
{
    const fm1param_t *p = &c->params[fpp_slot[s].entry];
    if ((p->flags & FM1P_META) && p->target) {
        int32_t u = p->target();
        if (u >= 0 && (uint32_t)u < c->nparams)
            p = &c->params[u];
    }
    return p;
}
static int fpp_on(const fp_dev_t *d)
{
    return fpp_n && d->c && d->c->params && fp_loaded >= 0 && (fpp_fixed < 0 || fp_loaded == fpp_fixed);
}
/* the firmware is up and on its patch: writes may go in */
static int fpp_settled(const fp_dev_t *d)
{
    return d->ms >= d->boot_ms && d->preset_at == fp_preset_want && !d->track_pending
        && (int32_t)(d->ms - fpp_quiet_until) >= 0;
}
static void fpp_set(fp_dev_t *d, int s, int32_t v)
{
    const fm1param_t *p = &d->c->params[fpp_slot[s].entry];
    if (p->set)
        p->set(v);
}
static void fpp_pend(int s, int32_t v)
{
    fpp_pend_val[s] = v;
    fpp_pend_seq[s] = ++fpp_seq;
}
/* K_PARAM: a = slot, v = value */
static void fpp_cmd(fp_dev_t *d, int s, int32_t v)
{
    if (!fpp_on(d) || s < 0 || s >= fpp_n)
        return;
    if (fpp_settled(d) && !fpp_seq)
        fpp_set(d, s, v);
    else
        fpp_pend(s, v);                                  /* (behind what already waits: in order) */
}
/* Low, on the worker: the ordinary slots' texts into the params block it is about to publish (fm1core.h: text() only
 * formats its argument and may be called from any thread); remade when the value moved, the label epoch or the
 * power-on did */
static void fpp_texts(const fm1core_t *c, uint8_t *pp)
{
    static int32_t done_v[FPP_MAX];
    static uint8_t done[FPP_MAX];
    static char text[FPP_MAX][28];
    static uint32_t epoch, boots;
    const uint32_t *h = (const uint32_t *)pp;
    if (!fpp_n || !c || !c->params || h[0] != SHM_PP_MAGIC)
        return;
    if (h[3] != epoch || h[6] != boots) {
        epoch = h[3];
        boots = h[6];
        memset(done, 0, sizeof done);
    }
    for (int s = 0; s < fpp_n; s++) {
        fpp_shm_slot_t *o = (fpp_shm_slot_t *)(pp + SHM_PP_SLOT0 + (uint32_t)s * SHM_PP_SLOTSZ);
        const fm1param_t *p = &c->params[fpp_slot[s].entry];
        if (fpp_slot[s].meta)
            continue;
        if (!done[s] || done_v[s] != o->value) {
            text[s][0] = 0;
            if (p->text)
                p->text(o->value, text[s], sizeof text[s]);
            else
                snprintf(text[s], sizeof text[s], "%d", (int)o->value);
            done[s] = 1;
            done_v[s] = o->value;
        }
        memcpy(o->text, text[s], sizeof o->text);        /* (the block may be a fresh copy of run()'s) */
    }
}
static void fpp_reset(void)                              /* a power-on: nothing read yet */
{
    fpp_ready = 0;
    fpp_have_epoch = 0;
    fpp_last_preset = -1;
}
static void fpp_meta_fill(const fm1core_t *c)
{
    int m = 0;
    for (int s = 0; s < fpp_n && m < FPP_META_MAX; s++) {
        const fm1param_t *p;
        fpp_shm_meta_t *mt;
        if (!fpp_slot[s].meta)
            continue;
        p = fpp_entry(c, s);
        mt = (fpp_shm_meta_t *)(fpp_blk + SHM_PP_META0 + (uint32_t)m * SHM_PP_METASZ);
        memset(mt, 0, sizeof *mt);
        mt->slot = (uint16_t)s;
        mt->min = p->min;
        mt->max = p->max;
        snprintf(mt->name, sizeof mt->name, "%s", p->name ? p->name : "");
        if ((p->flags & FM1P_ENUM) && p->names) {
            int32_t k, nn = p->max - p->min + 1;
            mt->flags = 1;
            mt->nnames = (uint8_t)(nn > 24 ? 24 : nn < 0 ? 0 : nn);
            for (k = 0; k < mt->nnames; k++)
                snprintf(mt->names[k], sizeof mt->names[k], "%s", p->names[k] ? p->names[k] : "");
        }
        fpp_min[s] = p->max > p->min ? p->min : 0;
        fpp_max[s] = p->max > p->min ? p->max : 0;
        m++;
    }
    fpp_gen++;
}
/* after each device ms; frame: a device frame was run; low: on run()'s thread (Latency Low): the value texts of the
 * ordinary slots are left to the worker (fpp_texts), only the META slots' (whose entry depends on the firmware's state)
 * are made here */
static int fpp_last_low = -1;
static void fpp_tick(fp_dev_t *d, int frame, int low)
{
    const fm1core_t *c = d->c;
    uint32_t g, relabel;
    if (!fpp_on(d))
        return;
    if (d->preset_at != fpp_last_preset) {               /* a Presets step: the patch loads, writes wait a little */
        fpp_last_preset = d->preset_at;
        fpp_quiet_until = d->ms + 60u;
    }
    if ((g = fpp_st_gen) != fpp_st_seen) {               /* an LV2 state restored: its values, after its patch */
        fpp_st_seen = g;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        memset(fpp_pend_seq, 0, sizeof fpp_pend_seq);
        fpp_seq = 0;
        for (int s = 0; s < fpp_n; s++)
            if (fpp_st_has[s])
                fpp_pend(s, fpp_st_val[s]);
        fpp_quiet_until = d->ms + 60u;
    }
    if (fpp_seq && fpp_settled(d)) {                     /* what waited, in its order */
        for (;;) {
            int best = -1;
            for (int s = 0; s < fpp_n; s++)
                if (fpp_pend_seq[s] && (best < 0 || fpp_pend_seq[s] < fpp_pend_seq[best]))
                    best = s;
            if (best < 0)
                break;
            fpp_pend_seq[best] = 0;
            fpp_set(d, best, fpp_pend_val[best]);
        }
        fpp_seq = 0;
    }
    if (!frame)
        return;
    relabel = fpp_label_epoch;
    if (low != fpp_last_low) {                           /* (who makes the texts changed: all of them again) */
        fpp_last_low = low;
        fpp_label_epoch++;
    }
    if (c->param_epoch) {
        uint32_t ep = c->param_epoch();
        if (!fpp_have_epoch || ep != fpp_epoch_seen) {
            fpp_epoch_seen = ep;
            fpp_have_epoch = 1;
            fpp_meta_fill(c);
            fpp_label_epoch++;
        }
    } else if (!fpp_have_epoch) {
        fpp_meta_fill(c);
        fpp_have_epoch = 1;
        fpp_label_epoch++;
    }
    for (int s = 0; s < fpp_n; s++) {
        const fm1param_t *p = &c->params[fpp_slot[s].entry];
        int32_t v = p->get ? p->get() : 0;
        fpp_shm_slot_t *o = (fpp_shm_slot_t *)(fpp_blk + SHM_PP_SLOT0 + (uint32_t)s * SHM_PP_SLOTSZ);
        if (v != o->value || !o->sym[0] || relabel != fpp_label_epoch) {   /* (the text: when the value moved or
                                                          * the descriptors may have) */
            const fm1param_t *t = fpp_slot[s].meta ? fpp_entry(c, s) : p;
            o->value = v;
            if (!o->sym[0])
                memcpy(o->sym, fpp_slot[s].sym, sizeof o->sym);
            fpp_gen++;
            if (low && !fpp_slot[s].meta)
                goto next;                               /* (the worker's: fpp_texts) */
            o->text[0] = 0;
            if (t->text)
                t->text(v, o->text, sizeof o->text);
            else
                snprintf(o->text, sizeof o->text, "%d", (int)v);
        }
    next:
        __atomic_store_n(&fpp_val[s], v, __ATOMIC_RELAXED);
    }
    if (d->ms >= d->boot_ms)
        __atomic_store_n(&fpp_ready, 1, __ATOMIC_RELEASE);
    {
        uint32_t *h = (uint32_t *)fpp_blk, n[8] = {SHM_PP_MAGIC, 1, SHM_PP_SIZE, fpp_label_epoch, (uint32_t)fpp_n, 0,
                                                    fp_boots, fpp_ready ? 1u : 0u};
        for (int s = 0; s < fpp_n; s++)
            n[5] += fpp_slot[s].meta;
        if (memcmp(h, n, sizeof n)) {
            memcpy(h, n, sizeof n);
            fpp_gen++;
        }
    }
}

/* ---- run(): the ports */
static const float *fpp_in[FPP_MAX];
static float *fpp_out[FPP_MAX][3];                       /* _val, _min, _max */
static int32_t fpp_last[FPP_MAX];
static int fpp_have_last;
static void fpp_connect(uint32_t port, void *data)
{
    for (int s = 0; s < fpp_n; s++) {
        uint32_t p0 = fpp_port[s], np = fpp_slot[s].meta ? 4u : 2u;
        if (port >= p0 && port < p0 + np) {
            if (port == p0)
                fpp_in[s] = (const float *)data;
            else
                fpp_out[s][port - p0 - 1u] = (float *)data;
            return;
        }
    }
}
/* the inputs' changes, queued at frame 0 (with the other controls); the outputs */
static void fpp_run(void)
{
    int ready = __atomic_load_n(&fpp_ready, __ATOMIC_ACQUIRE);
    for (int s = 0; s < fpp_n; s++) {
        int32_t v = fpp_in[s] ? (int32_t)lrintf(*fpp_in[s]) : 0;
        if (fpp_in[s]) {
            if (fpp_have_last && v != fpp_last[s])
                fp_push(K_PARAM, (uint8_t)s, v);
            fpp_last[s] = v;
        }
        if (fpp_out[s][0])
            *fpp_out[s][0] = (float)(ready ? __atomic_load_n(&fpp_val[s], __ATOMIC_RELAXED) : v);
        if (fpp_out[s][1])
            *fpp_out[s][1] = (float)(ready ? fpp_min[s] : 0);
        if (fpp_out[s][2])
            *fpp_out[s][2] = (float)(ready ? fpp_max[s] : 0);
    }
    fpp_have_last = 1;
}

/* ---- instantiate: the slots of the URI's firmware */
static void fpp_init(const char *uri)
{
    void *dl = 0;
    const fm1core_t *c;
    fpp_n = 0;
    fpp_fixed = -1;
    fpp_nports = FP_NPORT;
    fpp_ready = 0;
    fpp_have_last = 0;
    fpp_seq = 0;
    memset(fpp_pend_seq, 0, sizeof fpp_pend_seq);
    memset(fpp_in, 0, sizeof fpp_in);
    memset(fpp_out, 0, sizeof fpp_out);
    memset(fpp_blk, 0, sizeof fpp_blk);
    fpp_gen++;
    if (strcmp(uri, FP_URI_FELUCCA))
        return;
    snprintf(fpp_fixed_id, sizeof fpp_fixed_id, "felucca");
    fpp_fixed = fp_core_index(fpp_fixed_id);
    if (fpp_fixed < 0) {
        fprintf(stderr, "fm1player: %s needs the %s core: silent\n", uri, fpp_fixed_id);
        return;
    }
    if ((c = fpp_peek(fp_core_file[fpp_fixed], &dl)))
        fpp_n = fpp_build(c, fpp_slot, FPP_MAX);
    if (dl)
        dlclose(dl);
    fpp_layout();
}

/* ---- the LV2 state: #params, "sym=value" lines */
static void fpp_state_save(char *buf, size_t n)
{
    size_t o = 0;
    buf[0] = 0;
    if (!fpp_n || !__atomic_load_n(&fpp_ready, __ATOMIC_ACQUIRE))
        return;
    for (int s = 0; s < fpp_n && o + 48 < n; s++)
        o += (size_t)snprintf(buf + o, n - o, "%s=%d\n", fpp_slot[s].sym, (int)__atomic_load_n(&fpp_val[s], __ATOMIC_RELAXED));
}
static void fpp_state_restore(const char *txt)          /* NULL: none (a preset): nothing waits any more */
{
    memset(fpp_st_has, 0, sizeof fpp_st_has);
    while (txt && *txt) {
        const char *eq = strchr(txt, '='), *nl = strchr(txt, '\n');
        if (!nl)
            nl = txt + strlen(txt);
        if (eq && eq < nl)
            for (int s = 0; s < fpp_n; s++)
                if ((size_t)(eq - txt) == strlen(fpp_slot[s].sym) && !strncmp(txt, fpp_slot[s].sym, (size_t)(eq - txt))) {
                    fpp_st_val[s] = (int32_t)strtol(eq + 1, 0, 10);
                    fpp_st_has[s] = 1;
                    break;
                }
        txt = *nl ? nl + 1 : nl;
    }
    __atomic_thread_fence(__ATOMIC_RELEASE);
    fpp_st_gen++;
}

/* ---- for gen_ttl.py: the slots of a core file, one line each:
 *   in-port  symbol  meta  name  min  max  def  flags  unit  path  names (|-separated)
 * (tab-separated; a META slot's line is its entry as the descriptor has it before the power-on). Returns the bytes
 * written (< n), -1: the core can't be read. */
LV2_SYMBOL_EXPORT int fm1player_params_describe(const char *core_file, char *buf, uint32_t n)
{
    static fpp_slot_t sl[FPP_MAX];
    void *dl = 0;
    const fm1core_t *c = fpp_peek(core_file, &dl);
    int ns, o = 0;
    uint32_t port = FP_NPORT;
    if (!c) {
        if (dl)
            dlclose(dl);
        return -1;
    }
    ns = fpp_build(c, sl, FPP_MAX);
    buf[0] = 0;
    for (int s = 0; s < ns && (uint32_t)o < n; s++) {
        const fm1param_t *p = &c->params[sl[s].entry];
        o += snprintf(buf + o, n - (uint32_t)o, "%u\t%s\t%d\t%s\t%d\t%d\t%d\t%u\t%s\t%s\t", port, sl[s].sym, sl[s].meta,
                      p->name ? p->name : "", (int)p->min, (int)p->max, (int)p->def, (unsigned)p->flags,
                      p->unit ? p->unit : "", p->path ? p->path : "");
        if ((p->flags & FM1P_ENUM) && p->names)
            for (int32_t k = 0; k <= p->max - p->min && (uint32_t)o < n; k++)
                o += snprintf(buf + o, n - (uint32_t)o, "%s%s", k ? "|" : "", p->names[k] ? p->names[k] : "");
        if ((uint32_t)o < n)
            o += snprintf(buf + o, n - (uint32_t)o, "\n");
        port += sl[s].meta ? 4u : 2u;
    }
    dlclose(dl);
    return (uint32_t)o < n ? o : -1;
}
