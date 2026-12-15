#!/usr/bin/python3
# -*- coding: utf-8 -*-
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Ronald Summers and contributors
"""FM1Player's widget: the whole FM-1 as a uniwidgets declaration (zynthian's Tk and Qt UIs, and
uniwidgets.standalone / amyx_ui with a jalv-hosted FM1Player): the running firmware's own screen
embedded in the unit's panel, its 27 keys, 14 buttons, seven endless knobs, MASTER and every LED,
played by touch (several keys at once, a button held while keys play, holds of any length).

DEVICE: the panel laid out like the unit, the screen embedded (an integer scale where it fits, so
the pixels stay sharp). SCREEN: the screen as large as fits, the knobs and buttons beside it, keys
from a MIDI keyboard (Notes as keys). The SCREEN / DEVICE button switches.

PARAMS (a firmware's own URI, e.g. urn:fm1player:felucca, whose parameters are ports p_*): pages of
sections, one section per port group (the device's pages: Envelope, LFO, Engine ..), the groups packed
into pages of at most eight controls; the tabs (and up / down) pick the page, DEV or SCRN go back.
Picking one of zynthian's own pages of those controllers shows their PARAMS page. The
controllers follow the firmware (its panel, its patches); the engine-dependent slots (p_e1..p_e8) are
labelled with the firmware's own names and value names from the params block in the shared memory.
Nothing here is specific to one firmware: any URI with p_* ports and groups gets its pages.

The plugin publishes its screen and a panel block (LEDs, what is held, knob turns, the firmware's
button names and knob captions) to /dev/shm/fm1player_<pid of its host process>; this module reads
it (FM1Shm, written from the format in ZYNTHIAN-DEVELOPERS.md). The controls drive the plugin's
panel ports: key_00..key_26 (velocity while held), hold_* (momentary buttons), the relative knob
ports (wrapping) and level (MASTER).

zynthian's knobs: two encoder groups, A = KNOB1..KNOB4, B = SELECT, PRESETS, ALGORITHM, MASTER
(left / right switch them; touching a knob selects its group); up / down turn SELECT (a menu's
cursor). HOLD arms a latch: the next pressed key or button stays held until tapped again (a long
press latches too); BACK lets go of every latch. Guards: OCT- and OCT+ (update mode on several
firmwares, with HOME on ChoralRoot) are never held together through a latch, and ZEN-1's SAVE
(held 3 s = reset everything) is let go of after 2.5 s when latched; fingers on the panel can do
both deliberately.

Without uniwidgets (0.2.0, API 0.6) the screen-only Tk widget (zynthian_widget_fm1player_tk.py)
is used."""

import mmap
import os
import struct
import time

try:
    import uniwidgets as zw
    _ok = tuple(getattr(zw, "API", (0, 0))) >= (0, 6) and tuple(zw.API)[0] == 0
except Exception:
    zw, _ok = None, False

# ---- the shared memory file (ZYNTHIAN-DEVELOPERS.md, "The shared memory file") ----------------------

SHM_PATH = "/dev/shm/fm1player_{}"
SHM_MAGIC = 0x31504D46          # "FMP1"
PB_MAGIC = 0x42504D46           # "FMPB"
PP_MAGIC = 0x52504D46           # "FMPR": the params block, after the panel block (header bit 1)
PP_SIZE, PP_SLOTS, PP_SLOT, PP_META0, PP_METASZ = 16384, 160, 64, 32 + 160 * 64, 328
HEADER = 32
READER_OFF = 24                 # header word 6: bumped while the screen is shown (the plugin converts it only then)
NKEY, NBTN = 27, 14
BUTTONS = ["FX", "SEL", "ENV", "LFO", "EDIT", "GLO", "HOME", "SAVE", "ARP", "SEQ", "PLAY", "REC", "OCT-", "OCT+"]
B = {n: i for i, n in enumerate(BUTTONS)}
ROLES = ["SELECT", "ALGORITHM", "PRESETS", "KNOB1", "KNOB2", "KNOB3", "KNOB4"]


def _cstr(b):
    return bytes(b).split(b"\0", 1)[0].decode("utf-8", "replace")


class Panel:
    """The panel block, decoded (version 1); an empty one when the plugin publishes none"""

    def __init__(self, raw=None):
        self.raw = raw
        if raw is None:
            self.led_key, self.led_btn, self.green, self.flags = bytes(NKEY), bytes(NBTN), 0, 0
            self.keys, self.buttons, self.turns, self.master, self.epoch = 0, 0, [0] * 7, 0, 0
            self.fw_id = self.fw_name = ""
            self.names, self.captions, self.boots = [""] * NBTN, [""] * 8, 0
            return
        self.led_key = raw[12:39]
        self.led_btn = raw[39:53]
        self.green, self.flags = raw[53], raw[54]
        self.keys, self.buttons = struct.unpack_from("<II", raw, 56)
        self.turns = list(struct.unpack_from("<7i", raw, 64))
        self.master, self.epoch = struct.unpack_from("<iI", raw, 92)
        self.fw_id, self.fw_name = _cstr(raw[100:132]), _cstr(raw[132:164])
        self.names = [_cstr(raw[164 + 12 * i:176 + 12 * i]) for i in range(NBTN)]
        self.captions = [_cstr(raw[332 + 20 * i:352 + 20 * i]) for i in range(8)]
        self.boots = struct.unpack_from("<I", raw, 492)[0]


class Params:
    """The params block, decoded (version 1): each slot's value and the firmware's text (by symbol),
    the META slots' names, ranges and value names; empty without one"""

    def __init__(self, raw=None):
        self.epoch, self.ready, self.slots, self.meta = 0, False, {}, {}
        if raw is None:
            return
        _, _, _, self.epoch, n, nmeta, _, flags = struct.unpack_from("<8I", raw, 0)
        self.ready = bool(flags & 1)
        order = []
        for i in range(min(n, PP_SLOTS)):
            o = 32 + PP_SLOT * i
            sym = _cstr(raw[o + 4:o + 36])
            order.append(sym)
            self.slots[sym] = (struct.unpack_from("<i", raw, o)[0], _cstr(raw[o + 36:o + 64]))
        for m in range(min(nmeta, 8)):
            o = PP_META0 + PP_METASZ * m
            slot, fl, nn = struct.unpack_from("<HBB", raw, o)
            lo, hi = struct.unpack_from("<ii", raw, o + 4)
            if slot < len(order):
                self.meta[order[slot]] = {"name": _cstr(raw[o + 12:o + 36]), "min": lo, "max": hi,
                                          "names": [_cstr(raw[o + 36 + 12 * k:o + 48 + 12 * k]) for k in range(nn)]}

    def text(self, sym, value):
        """The firmware's text for the slot's value, if the block has that value"""
        v = self.slots.get(sym)
        if v is not None and v[0] == int(round(value)) and v[1]:
            return v[1]
        m = self.meta.get(sym)
        if m and m["names"] and m["min"] <= int(round(value)) <= m["max"]:
            k = int(round(value)) - m["min"]
            if k < len(m["names"]):
                return m["names"][k]
        return None


class FM1Shm:
    """Maps /dev/shm/fm1player_<pid> and reads consistent copies: the screen (RGB888) and the panel"""

    def __init__(self):
        self.pid = None
        self.mm = None
        self.fd = None
        self.t_try = 0.0
        self.t_touch = 0.0
        self.touches = 0
        self.writable = False
        self.seq = None
        self.frame = None       # (data, w, h, seq)
        self.panel = Panel()
        self.params = Params()

    def close(self):
        for f in (lambda: self.mm.close(), lambda: os.close(self.fd)):
            try:
                f()
            except Exception:
                pass
        self.mm = self.fd = None
        self.writable = False
        self.seq = None

    def attach(self, pid, now):
        """Map the file of pid (again when the pid changed; while missing, once a second)"""
        if pid != self.pid:
            self.close()
            self.pid, self.t_try = pid, 0.0
            self.frame, self.panel, self.params = None, Panel(), Params()
        if self.mm is not None or pid is None or now - self.t_try < 1.0:
            return self.mm is not None
        self.t_try = now
        try:
            try:        # (read-write for the reader word only; another user's file: read-only, 1 frame a second)
                self.fd, self.writable = os.open(SHM_PATH.format(pid), os.O_RDWR), True
            except OSError:
                self.fd, self.writable = os.open(SHM_PATH.format(pid), os.O_RDONLY), False
            size = os.fstat(self.fd).st_size
            if size < HEADER:
                raise ValueError("short")
            self.mm = mmap.mmap(self.fd, size, access=mmap.ACCESS_READ)
        except Exception:
            self.close()
        return self.mm is not None

    def touch(self, now):
        """Tell the plugin the screen is shown (the header's reader word, every 0.25 s)"""
        if self.writable and now - self.t_touch >= 0.25:
            self.t_touch = now
            self.touches = (self.touches + 1) & 0xFFFFFFFF or 1
            try:
                os.pwrite(self.fd, struct.pack("<I", self.touches), READER_OFF)
            except OSError:
                self.writable = False

    def read(self):
        """Take a new frame and panel if the plugin published one; True when something changed"""
        mm = self.mm
        if mm is None:
            return False
        try:
            magic, version, seq, w, h, fmt, feat = struct.unpack_from("<IIIHHII", mm, 0)
            if magic != SHM_MAGIC or version != 1 or fmt != 1 or seq & 1 or seq == self.seq:
                return False
            n = w * h * 3
            if w < 1 or h < 1 or HEADER + n > len(mm):
                return False
            data = mm[HEADER:HEADER + n]
            raw = rawp = None
            off = HEADER + n
            if feat & 1 and off + 512 <= len(mm):
                raw = mm[off:off + 512]
            if feat & 2 and off + 512 + PP_SIZE <= len(mm):
                rawp = mm[off + 512:off + 512 + PP_SIZE]
            if struct.unpack_from("<I", mm, 8)[0] != seq:
                return False        # written meanwhile: the next poll takes it
            if raw is not None:
                pm, pv = struct.unpack_from("<II", raw, 0)
                raw = raw if pm == PB_MAGIC and pv == 1 else None
            if rawp is not None:
                pm, pv = struct.unpack_from("<II", rawp, 0)
                rawp = rawp if pm == PP_MAGIC and pv == 1 else None
            self.seq = seq
            self.frame = (data, w, h, seq)
            self.panel = Panel(raw)
            self.params = Params(rawp)
            return True
        except Exception:
            return False


# ---- the panel ----------------------------------------------------------------------------------------

NOTE = ["C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"]
WHITE = [k for k in range(NKEY) if NOTE[(53 + k) % 12][-1] != "#"]
BLACK = [k for k in range(NKEY) if NOTE[(53 + k) % 12][-1] == "#"]


def note_name(k):
    n = 53 + k
    return f"{NOTE[n % 12]}{n // 12 - 1}"


def bsym(name):
    return name.lower().replace("-", "_dn").replace("+", "_up")


# Firmwares and their destructive holds (the plugin's ids). OCT- + OCT+ held 5 s = update mode (ZEN-1,
# Vector37, the fm1-base firmwares; ChoralRoot with HOME): never both through a latch. ZEN-1 SAVE held
# 3 s = reset everything: a latched SAVE is let go of after 2.5 s.
COMBOS = [("hold_oct_dn", "hold_oct_up")]
LATCH_MAX = {"zen1": {"hold_save": 2500}}

if _ok:
    API = (0, 6)

    # the look of the controller simulators: a flat dark surface, simple caps, the LED colours
    SURFACE, EDGE = zw.Color("#232428"), zw.Color("#3a3b40")
    CAP, KEYCAP = zw.Color("#33343a"), zw.Color("#2a2b30")
    WHITE_LED, ORANGE, RED, GREEN = zw.Color("#f2f2f2"), zw.Color("#ff8c1a"), zw.Color("#ff3b30"), zw.Color("#34d058")
    BEZEL = zw.Color("#101113")

    def _surface(g, node):
        """A backdrop: the unit's body"""
        g.rect(1, 1, g.w - 2, g.h - 2, color=SURFACE, outline=EDGE, width=2, radius=int(8 * g.scale))

    def _bezel(g, node):
        g.rect(0, 0, g.w, g.h, color=BEZEL, outline=EDGE, width=1, radius=int(4 * g.scale))

    class FM1Player(zw.Widget):
        title = "FM1PLAYER"
        # (updown: the views, for the runtime's search when zynthian's own page is picked: a PARAMS page of
        # that page's controllers is shown; the arrows themselves are handled below)
        nav = zw.Nav(updown="view", leftright="group", keep_group=("fw",))
        margin = 2
        # the whole width for the panel: zynthian hides its controller column while it is shown (uniwidgets
        # API 0.7, zynthian's SIDEBAR; older ones keep the column, the panel letterboxes into the rest)
        sidebar = False
        PAGES_MAX = 22
        view = zw.state(0, count=2 + PAGES_MAX)   # 0 DEVICE, 1 SCREEN, 2 + k the PARAMS page k (p_* ports)
        labels = zw.state(0)                # moves when the params block's names changed (a rebuild)
        fw = zw.state("")                   # the running firmware's id (labels, guards)
        left_out = ["btn_*"]                # (the tap buttons are for zynthian's own pages)
        optional = ["presets", "p_*"] + [f"key_{k:02d}" for k in range(NKEY)] + ["hold_" + bsym(b) for b in BUTTONS]

        @property
        def mode(self):
            """0 DEVICE, 1 SCREEN, 2 PARAMS"""
            return min(2, self.view)

        @mode.setter
        def mode(self, m):
            self.view = m if m < 2 else 2 + self.page

        @property
        def page(self):
            return max(0, self.view - 2)

        @page.setter
        def page(self, k):
            self.view = 2 + k

        def __init__(self):
            self.shm = FM1Shm()
            self.boots = None
            self.pp_epoch = None

        # the shared memory: the image's source (polled at its fps), the panel with it

        def frame(self):
            """The screen's source (the Image node polls it while shown)"""
            return self._read(True)

        def _read(self, shown):
            now = time.monotonic()
            if self.shm.attach(self.plugin_pid(), now) and shown:
                self.shm.touch(now)
            if self.shm.mm is not None and self.shm.read():
                pb = self.shm.panel
                if self.boots is not None and pb.boots != self.boots:
                    self.unlatch()          # (a firmware switch or a reboot: nothing stays held)
                self.boots = pb.boots
                if pb.fw_id and pb.fw_id != self.fw:
                    self.fw = pb.fw_id
                pe = self.shm.params.epoch if self.shm.params.meta else None
                if pe != self.pp_epoch:
                    self.pp_epoch = pe
                    if self.mode == 2:
                        self.labels += 1    # (the engine's names on the PARAMS page)
            return self.shm.frame

        def poll(self):
            """The shared memory, read once a tick while the PARAMS page shows no screen (called from the
            DEVICE button's lit state, which the runtime evaluates every tick)"""
            if self.mode == 2:
                self._read(False)
            return False

        @property
        def pb(self):
            return self.shm.panel

        def fw_name(self):
            return self.pb.fw_name or ("FM1Player" if self.shm.mm is not None else "no screen")

        # the controls

        def key(self, k, w, h, x, y):
            return zw.Place(zw.Momentary(f"key_{k:02d}", label=note_name(k), value=100, shape="pill", face=KEYCAP,
                                         color=WHITE_LED, led=lambda k=k: self.pb.led_key[k],
                                         held=lambda k=k: self.pb.keys >> k & 1), x, y, w, h)

        def button(self, name, x, y, w, h):
            i = B[name]
            color = ORANGE if name == "PLAY" else RED if name == "REC" else WHITE_LED
            sym = "hold_" + bsym(name)
            return zw.Place(zw.Momentary(sym, label=lambda i=i, name=name: self.pb.names[i] or name,
                                         sub=lambda i=i, name=name: name if self.pb.names[i] not in ("", name) else "",
                                         led=lambda i=i: self.pb.led_btn[i], held=lambda i=i: self.pb.buttons >> i & 1,
                                         color=color, face=CAP, latch_max_ms=LATCH_MAX.get(self.fw, {}).get(sym)),
                            x, y, w, h)

        def encoder(self, sym, role, x, y, w, h, group):
            r = ROLES.index(role)
            return zw.Place(zw.Encoder(sym, label=role, caption=lambda r=r: self.pb.captions[r], face=CAP,
                                       turns=lambda r=r: self.pb.turns[r], group=group), x, y, w, h)

        def screen(self, x, y, s):
            return [zw.Place(zw.Canvas(_bezel, fps=1), x - 8, y - 8, s + 16, s + 16),
                    zw.Place(zw.Image(self.frame, fps=30, label="FM1Player: waiting for the screen", bg=BEZEL), x, y, s, s)]

        def status(self, x, y, w, h, mode_label):
            gap = 6
            ws = [0.36, 0.12, 0.18, 0.16, 0.18]
            out, cx = [], x
            items = [zw.Label(self.fw_name(), role="text", size=0.45, align="center"), zw.NativeButton("Z"), zw.Toggle("notes", label="MIDI KEYS"),
                     zw.Button("HOLD", on=lambda: self.latch_armed or bool(self.latched()), accent="warning",
                               on_tap=self.hold), zw.Button(mode_label, on_tap=self.toggle_mode)]
            if self.pages():                # a firmware's URI (its name is the plugin's): its parameter pages
                items[0] = zw.Button("PARAMS", on_tap=self.to_params)
                ws = [0.21, 0.1, 0.25, 0.2, 0.24]
            for it, f in zip(items, ws):
                cw = (w - gap * (len(ws) - 1)) * f
                out.append(zw.Place(it, cx, y, cw, h))
                cx += cw + gap
            return out

        def build(self):
            if self.view >= 2:
                if self.view - 2 < len(self.pages()):
                    return self.params_mode()
                return self.device()                # (a page that isn't there: the runtime's search)
            if self.mode == 0:
                return self.device()
            return self.screen_mode()

        # PARAMS: the firmware's parameter ports (p_*), a section per port group, pages of at most PAGE_MAX

        PAGE_MAX = 8
        # tab labels: five characters at most (13 tabs share 800 px), short names for the long ones
        SHORT = {"Envelope": "ENV", "Arpeggiator": "ARP", "Modulation": "MOD", "Engine": "ENG", "Global": "SONG",
                 "Reverb": "REV", "Pattern": "PATT", "Sends": "SENDS", "Device": "DEV", "Screen": "SCRN"}

        def _group(self, z):
            g = getattr(z, "group_name", None) or getattr(z, "group_symbol", None) or "Parameters"
            if g.startswith("g_"):
                g = g[2:].replace("_", " ").title()
            return g

        def pages(self):
            """[(tab, [(group, [syms])])]: the p_* controllers by group, groups in their order, packed"""
            proc = self.processor
            ctrls = getattr(proc, "controllers_dict", None) or {}
            groups = {}
            for sym, z in ctrls.items():
                if sym.startswith("p_") and not sym.endswith(("_val", "_min", "_max", "_set")):
                    groups.setdefault(self._group(z), []).append(sym)
            pages, cur, n = [], [], 0
            for g, syms in groups.items():
                if cur and n + len(syms) > self.PAGE_MAX:
                    pages.append(cur)
                    cur, n = [], 0
                cur.append((g, syms))
                n += len(syms)
            if cur:
                pages.append(cur)
            return [(self.SHORT.get(p[0][0], p[0][0]).upper()[:5], p) for p in pages]

        def p_label(self, sym):
            m = self.shm.params.meta.get(sym)
            if m and m["name"]:
                return m["name"]
            z = self.zctrl(sym)
            return getattr(z, "short_name", None) or getattr(z, "name", None) or sym

        def p_fmt(self, value, zctrl):
            t = self.shm.params.text(getattr(zctrl, "symbol", ""), value)
            if t is not None:
                return t
            return str(int(round(value)))

        def p_control(self, sym):
            z = self.zctrl(sym)
            label = self.p_label(sym)
            ticks = getattr(z, "ticks", None) if z is not None else None
            if ticks and len(ticks) <= 4:
                return zw.auto(sym, label=label)          # a selector (or a toggle)
            return zw.Fader(sym, label=label, fmt=self.p_fmt, steps=list(ticks) if ticks else None)

        def params_mode(self):
            pages = self.pages()
            p = min(self.page, len(pages) - 1)
            _, groups = pages[p]
            # (the tabs are the views: DEVICE, SCREEN, then the pages; the poll rides on Z's lit state)
            head = zw.Row(zw.TabBar(["DEV", "SCRN"] + [t for t, _ in pages], bind="view", weight=14),
                          zw.Button("Z", on=self.poll, on_tap=self.collapse, accent="host", weight=1), weight=1)
            body = zw.Row(*(zw.Section(g.upper(), *(self.p_control(s) for s in syms), weight=max(1, len(syms)))
                            for g, syms in groups), weight=7)
            return zw.Column(head, body)

        def to_device(self):
            self.mode = 0


        def to_params(self):
            self.frame()
            self.mode = 2

        def device(self):
            # reference 1000 x 600 (1280 x 800: 1.28; the 380 screen is 486 px: 2x, sharp; 1920 x 1200: 3x)
            S = 380
            kx = 620
            kids = [zw.Place(zw.Canvas(_surface, fps=1), 0, 0, 1000, 600)]
            # KNOB1..4 first: their group (A) is the one selected at the start
            kids += [self.encoder(f"k{i + 1}", f"KNOB{i + 1}", kx + i * 93, 10, 88, 108, "A") for i in range(4)]
            # left column: MASTER, SELECT / PRESETS, ALGORITHM / OCT- OCT+
            # (group B in zynthian's knob order: SELECT, PRESETS, ALGORITHM, MASTER)
            kids += [self.encoder("select", "SELECT", 108, 10, 92, 100, "B"),
                     self.encoder("presets", "PRESETS", 12, 118, 92, 100, "B"),
                     self.encoder("algorithm", "ALGORITHM", 108, 118, 92, 100, "B"),
                     zw.Place(zw.Knob("level", label="MASTER", group="B"), 12, 10, 92, 100),
                     self.button("OCT-", 14, 236, 88, 60), self.button("OCT+", 110, 236, 88, 60)]
            kids += self.screen(218, 12, S)
            # right: the two rows of buttons, PLAY's green LED, the status strip
            rows = [["FX", "SEL", "ENV", "LFO", "EDIT", "GLO"], ["HOME", "SAVE", "ARP", "SEQ", "PLAY", "REC"]]
            bw, bp = 56, 62
            for r, names in enumerate(rows):
                for c, name in enumerate(names):
                    kids.append(self.button(name, kx + c * bp, 130 + r * 82, bw, 64))
            kids.append(zw.Place(zw.Led(lambda: self.pb.green, color=GREEN), kx + 4 * bp + 18, 278, 20, 16))
            kids += self.status(kx, 330, 372, 58, "SCREEN")
            # the keybed: black row above, white row below, 16 whites across
            pitch, kw = 978 / 16, 978 / 16 - 6
            x0 = 11
            whites = {k: i for i, k in enumerate(WHITE)}
            for k in WHITE:
                kids.append(self.key(k, kw, 96, x0 + whites[k] * pitch, 496))
            for k in BLACK:
                # between the white key below it and the next: its left neighbour's index + 0.5
                i = whites[k - 1] + 0.5
                kids.append(self.key(k, kw, 88, x0 + i * pitch, 402))
            return zw.Free(1000, 600, *kids)

        def screen_mode(self):
            # reference 1000 x 600: the screen 580 (1280 x 800: 742 px, 3x = 720), the rest beside it
            S = 580
            kids = [zw.Place(zw.Canvas(_surface, fps=1), 0, 0, 1000, 600)]
            kids += self.screen(10, 10, S)
            kx, kw = 610, 94
            encs = [("k1", "KNOB1", "A"), ("k2", "KNOB2", "A"), ("k3", "KNOB3", "A"), ("k4", "KNOB4", "A"),
                    ("select", "SELECT", "B"), ("presets", "PRESETS", "B"), ("algorithm", "ALGORITHM", "B")]
            for i, (sym, role, g) in enumerate(encs):
                kids.append(self.encoder(sym, role, kx + (i % 4) * 96, 6 + (i // 4) * 100, kw, 96, g))
            kids.append(zw.Place(zw.Knob("level", label="MASTER", group="B"), kx + 3 * 96, 106, kw, 96))
            names = ["FX", "SEL", "ENV", "LFO", "EDIT", "GLO", "HOME", "SAVE", "ARP", "SEQ", "PLAY", "REC", "OCT-", "OCT+"]
            for i, name in enumerate(names):
                kids.append(self.button(name, kx + (i % 4) * 96, 212 + (i // 4) * 72, 88, 64))
            kids.append(zw.Place(zw.Led(lambda: self.pb.green, color=GREEN), kx + 2 * 96 + 34, 212 + 3 * 72 + 22, 20, 20))
            kids += self.status(kx, 510, 380, 70, "DEVICE")
            return zw.Free(1000, 600, *kids)

        # HOLD, the mode, the guards

        def hold(self):
            if self.latched() or self.latch_armed:
                self.latch_arm(False)
                self.unlatch()
            else:
                self.latch_arm(True)

        def toggle_mode(self):
            self.mode = 1 if self.mode == 0 else 0

        def _held_by_latch(self, sym):
            return sym in self.latched()

        def can_latch(self, sym):
            """Never two members of a destructive combo through a latch"""
            for combo in COMBOS:
                if sym in combo and any(o != sym and (self.value(o) >= 0.5 or self._held_by_latch(o)) for o in combo):
                    return False
            return True

        @zw.on_set("hold_oct_dn", "hold_oct_up")
        def guard(self, sym, value):
            """A finger completing a destructive combo whose other half is latched: refused"""
            if value >= 0.5:
                for combo in COMBOS:
                    if sym in combo and any(o != sym and self._held_by_latch(o) for o in combo):
                        return False
            return True

        # zynthian's arrows: up / down turn SELECT (left / right: the encoder groups)

        def _turn_select(self, d):
            z = self.zctrl("select")
            if z is None:
                return False
            v = int(round(z.value))
            self.set("select", (v + d) % 128)
            return True

        def cuia_arrow_up(self, params=None):
            if self.mode == 2:
                self.page = (self.page - 1) % max(1, len(self.pages()))
                return True
            return self._turn_select(-1)

        def cuia_arrow_down(self, params=None):
            if self.mode == 2:
                self.page = (self.page + 1) % max(1, len(self.pages()))
                return True
            return self._turn_select(1)

    zynthian_widget_fm1player = zw.export(FM1Player)

else:
    # no uniwidgets (or an older one): the screen-only Tk widget
    import importlib.util as _ilu
    _p = os.path.join(os.path.dirname(os.path.abspath(__file__)), "zynthian_widget_fm1player_tk.py")
    _spec = _ilu.spec_from_file_location("zynthian_widget_fm1player_tk", _p)
    _mod = _ilu.module_from_spec(_spec)
    _spec.loader.exec_module(_mod)
    MULTI_INSTANCE = True
    zynthian_widget_fm1player = _mod.zynthian_widget_fm1player_tk
