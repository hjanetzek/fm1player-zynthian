# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Ronald Summers and contributors
"""The device panel widget (widget/zynthian_widget_fm1player.py, a uniwidgets declaration) against a
fake shared memory file in the plugin's format (ZYNTHIAN-DEVELOPERS.md) and the plugin's TTL: the
reader (screen, panel block, an old file without the block), the labels and lights, the keys and
held buttons on their ports, HOLD and its guards, the arrows, the encoder groups, the two modes.
Needs uniwidgets 0.2.0 (API 0.6): pytest with uniwidgets importable (PYTHONPATH).
    python3 -m pytest -q test/test_device_widget.py      (after make bundle: the TTL in build/)"""

import importlib.util
import os
import struct
import types

import pytest

zw = pytest.importorskip("uniwidgets")
if tuple(zw.API) < (0, 6):
    pytest.skip("uniwidgets API 0.6 needed", allow_module_level=True)
from uniwidgets import testing as T  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
TTL = os.path.join(ROOT, "build", "fm1player.lv2", "fm1player.ttl")


def load():
    spec = importlib.util.spec_from_file_location("zynthian_widget_fm1player",
                                                  os.path.join(ROOT, "widget", "zynthian_widget_fm1player.py"))
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


W = load()


class FakeShm:
    """Writes /dev/shm-style files as fm1player_lv2.c does (header, pixels, panel block)"""

    def __init__(self, path, block=True):
        self.path, self.block, self.seq = path, block, 0
        self.p = dict(led_key=[0] * 27, led_btn=[0] * 14, green=0, flags=1, keys=0, buttons=0, turns=[0] * 7,
                      master=716, epoch=0, fw_id="choralroot", fw_name="ChoralRoot",
                      names=W.BUTTONS[:], captions=[""] * 8, boots=1)
        self.write()

    def write(self, **kw):
        self.p.update(kw)
        p = self.p
        self.seq += 2
        hdr = struct.pack("<IIIHHII", W.SHM_MAGIC, 1, self.seq, 240, 240, 1, 1 if self.block else 0) + bytes(8)
        px = bytes([self.seq % 256, 0, 0]) * (240 * 240)
        pb = struct.pack("<III", W.PB_MAGIC, 1, 512) + bytes(p["led_key"]) + bytes(p["led_btn"]) + bytes(
            [p["green"], p["flags"], 0]) + struct.pack("<II", p["keys"], p["buttons"]) + struct.pack(
            "<7i", *p["turns"]) + struct.pack("<iI", p["master"], p["epoch"])
        pb += p["fw_id"].encode().ljust(32, b"\0") + p["fw_name"].encode().ljust(32, b"\0")
        pb += b"".join(n.encode().ljust(12, b"\0") for n in p["names"])
        pb += b"".join(c.encode().ljust(20, b"\0") for c in p["captions"])
        pb += struct.pack("<I", p["boots"])
        pb = pb.ljust(512, b"\0")
        with open(self.path, "wb") as f:
            f.write(hdr + px + (pb if self.block else b""))


@pytest.fixture
def panel(tmp_path, monkeypatch):
    monkeypatch.setattr(W, "SHM_PATH", str(tmp_path / "fm1player_{}"))
    shm = FakeShm(str(tmp_path / "fm1player_4242"))
    ports = T.ttl_ports(TTL) if os.path.exists(TTL) else []
    if not ports:
        pytest.skip("no build/fm1player.lv2/fm1player.ttl: make bundle first")
    p = T.processor_from_ports("FM1Player", ports)
    p.engine.proc = types.SimpleNamespace(pid=4242)
    rt, host = T.instance(W.FM1Player, p, size=(1280, 800))
    rt.tick()
    return rt, host, p, shm


def node(rt, sym):
    return next(n for n in rt.nodes if n.props.get("sym") == sym)


def val(p, sym):
    return p.controllers_dict[sym].value


def settle(rt, host, sec=0.1):
    for _ in range(int(sec / 0.02) + 1):
        host.clock.advance(0.02)
        rt.tick()


def test_reader_and_labels(panel):
    rt, host, p, shm = panel
    w = rt.w
    assert w.shm.frame is not None and w.shm.frame[1:3] == (240, 240)
    assert w.fw == "choralroot" and w.pb.fw_name == "ChoralRoot"
    shm.write(names=["FX", "KEY", "BASS", "LOCK", "EDIT", "OPT", "HOME", "SAVE", "PERF", "SEQ", "LOOP", "REC", "OCT-",
                     "OCT+"], captions=["Tempo", "", "", "Voicing", "", "", "", ""], led_key=[0] * 26 + [255],
              led_btn=[40] * 14, green=255, keys=1 << 3)
    settle(rt, host)
    sel = node(rt, "hold_sel")
    assert rt.states[sel.id]["text"] == "KEY" and rt.states[sel.id]["sub"] == "SEL"
    assert rt.states[node(rt, "hold_fx").id]["sub"] == ""          # same name: no second line
    assert rt.states[node(rt, "k1").id]["caption"] == "Voicing"
    assert rt.states[node(rt, "select").id]["caption"] == "Tempo"
    k26 = node(rt, "key_26")
    assert rt.states[k26.id]["glow"] and rt.states[k26.id]["a"] == 1.0
    assert rt.states[node(rt, "key_03").id]["echo"]                 # held by MIDI as keys: drawn pressed
    assert rt.states[sel.id]["a"] == pytest.approx(0.38)
    led = next(n for n in rt.nodes if n.kind == "led")
    assert rt.states[led.id]["glow"]


def test_old_file_without_panel_block(tmp_path, monkeypatch):
    monkeypatch.setattr(W, "SHM_PATH", str(tmp_path / "fm1player_{}"))
    FakeShm(str(tmp_path / "fm1player_7"), block=False)
    r = W.FM1Shm()
    assert r.attach(7, 100.0) and r.read()
    assert r.frame[1:3] == (240, 240) and r.panel.raw is None and r.panel.fw_id == ""


def test_keys_and_buttons_on_their_ports(panel):
    rt, host, p, shm = panel
    k = node(rt, "key_07")
    rt.press(k.id)
    assert val(p, "key_07") == 100
    edit = node(rt, "hold_edit")
    rt.press(edit.id)
    settle(rt, host, 3.0)                   # a 3 s hold stays a hold
    assert val(p, "hold_edit") == 1 and rt.w.latched() == []
    rt.release(edit.id)
    rt.release(k.id)
    assert val(p, "hold_edit") == 0 and val(p, "key_07") == 0


def test_hold_latch_and_guards(panel):
    rt, host, p, shm = panel
    w = rt.w
    dn, up = node(rt, "hold_oct_dn"), node(rt, "hold_oct_up")
    w.hold()                                # HOLD armed
    rt.press(dn.id)
    rt.release(dn.id)
    assert w.latched() == ["hold_oct_dn"] and val(p, "hold_oct_dn") == 1
    rt.press(up.id)                         # a finger on OCT+ while OCT- is latched: refused
    assert val(p, "hold_oct_up") == 0
    rt.release(up.id)
    w.hold()                                # HOLD again: everything let go
    settle(rt, host)
    assert w.latched() == [] and val(p, "hold_oct_dn") == 0
    # fingers alone may hold both (deliberately)
    rt.press(dn.id)
    rt.press(up.id)
    assert val(p, "hold_oct_dn") == 1 and val(p, "hold_oct_up") == 1
    w.hold()                                # armed: a third finger's latch of HOME is fine, but OCT+ not
    assert w.can_latch("hold_oct_up") is False
    rt.release(up.id)
    rt.release(dn.id)
    w.latch_arm(False)


def test_zen1_save_latch_is_let_go(panel):
    rt, host, p, shm = panel
    shm.write(fw_id="zen1", fw_name="ZEN-1")
    settle(rt, host)
    assert rt.w.fw == "zen1"
    save = node(rt, "hold_save")
    assert save.props["latch_max_ms"] == 2500
    rt.w.hold()
    rt.press(save.id)
    rt.release(save.id)
    settle(rt, host, 2.0)
    assert val(p, "hold_save") == 1
    settle(rt, host, 0.6)
    assert val(p, "hold_save") == 0 and rt.w.latched() == []


def test_a_reboot_lets_go_of_latches(panel):
    rt, host, p, shm = panel
    k = node(rt, "key_00")
    rt.w.hold()
    rt.press(k.id)
    rt.release(k.id)
    assert val(p, "key_00") == 100
    shm.write(boots=2)
    settle(rt, host)
    assert val(p, "key_00") == 0


def test_arrows_groups_and_modes(panel):
    rt, host, p, shm = panel
    assert rt.groups[rt.group] == ["k1", "k2", "k3", "k4"]          # A first
    assert rt.cuia("arrow_down") and val(p, "select") == 65
    p.controllers_dict["select"].value = 0
    assert rt.cuia("arrow_up") and val(p, "select") == 127           # wraps (the port is wrap-aware)
    rt.cuia("arrow_right")
    assert set(rt.groups[rt.group]) == {"select", "presets", "algorithm", "level"}
    rt.zynpot(1, 1)                                                  # PRESETS one detent
    assert val(p, "presets") == 65
    rt.w.toggle_mode()
    rt.tick()
    assert rt.w.mode == 1 and any(n.kind == "image" for n in rt.nodes)
    assert not any(n.props.get("sym", "").startswith("key_") for n in rt.nodes)


# ---- the PARAMS pages (a firmware's URI: urn:fm1player:felucca, fm1params.h) ------------------------------------------

TTL_FELUCCA = os.path.join(ROOT, "build", "fm1player.lv2", "fm1player_felucca.ttl")


def params_block(slots, meta, epoch=1):
    """A params block as fm1params.h writes it: slots [(sym, value, text)], meta {slot index: (name, lo, hi, names)}"""
    b = bytearray(W.PP_SIZE)
    struct.pack_into("<8I", b, 0, W.PP_MAGIC, 1, W.PP_SIZE, epoch, len(slots), len(meta), 1, 1)
    for i, (sym, v, text) in enumerate(slots):
        o = 32 + W.PP_SLOT * i
        struct.pack_into("<i", b, o, v)
        b[o + 4:o + 4 + len(sym)] = sym.encode()
        b[o + 36:o + 36 + len(text)] = text.encode()
    for m, (slot, (name, lo, hi, names)) in enumerate(sorted(meta.items())):
        o = W.PP_META0 + W.PP_METASZ * m
        struct.pack_into("<HBBii", b, o, slot, 1 if names else 0, len(names), lo, hi)
        b[o + 12:o + 12 + len(name)] = name.encode()
        for k, n in enumerate(names):
            b[o + 36 + 12 * k:o + 36 + 12 * k + len(n)] = n.encode()
    return bytes(b)


class FakeShmParams(FakeShm):
    """FakeShm with the params block (header bit 1)"""

    def __init__(self, path, slots, meta):
        self.slots, self.meta, self.epoch = slots, meta, 1
        super().__init__(path)

    def write(self, **kw):
        super().write(**kw)
        with open(self.path, "r+b") as f:
            hdr = bytearray(f.read(32))
            struct.pack_into("<I", hdr, 20, 3)
            f.seek(0)
            f.write(hdr)
            f.seek(0, 2)
            f.write(params_block(self.slots, self.meta, self.epoch))


@pytest.fixture
def felucca(tmp_path, monkeypatch):
    if not os.path.exists(TTL_FELUCCA):
        pytest.skip("no build/fm1player.lv2/fm1player_felucca.ttl: make bundle with cores/felucca.fm1core first")
    monkeypatch.setattr(W, "SHM_PATH", str(tmp_path / "fm1player_{}"))
    ports = T.ttl_ports(TTL_FELUCCA)
    syms = [q["symbol"] for q in ports if not q["out"]]
    pidx = [s for s in syms if s.startswith("p_")]
    slots = [(s, 0, "") for s in pidx]
    e1 = pidx.index("p_e1")
    slots[e1] = ("p_e1", 2, "TRI")
    shm = FakeShmParams(str(tmp_path / "fm1player_4243"), slots,
                        {e1: ("E1 WAVE", 0, 6, ["SAW", "SQR", "TRI", "SIN", "PWM", "SYNC", "SUB"])})
    p = T.processor_from_ports("FM1Player Felucca", ports)
    for q in ports:                         # the port groups, as zynthian's zctrls have them
        if not q["out"] and q.get("group"):
            p.controllers_dict[q["symbol"]].group_symbol = p.controllers_dict[q["symbol"]].group_name = q["group"]
    p.engine.proc = types.SimpleNamespace(pid=4243)
    rt, host = T.instance(W.FM1Player, p, size=(800, 400))
    rt.tick()
    return rt, host, p, shm


def test_params_pages_from_the_groups(felucca):
    rt, host, p, shm = felucca
    w = rt.w
    assert any(n.kind == "button" and n.props.get("label") == "PARAMS" for n in rt.nodes)
    tabs = [t for t, _ in w.pages()]
    assert tabs[:3] == ["PART", "ENV", "ENG"]
    assert "ENG" in tabs and all(len(t) <= 5 for t in tabs)
    for _, groups in w.pages():             # at most eight controls a page, every p_ input on one
        assert sum(len(s) for _, s in groups) <= w.PAGE_MAX
    shown = [s for _, groups in w.pages() for _, syms in groups for s in syms]
    assert sorted(shown) == sorted(s for s in p.controllers_dict if s.startswith("p_"))
    assert shown[0] == "p_part"
    w.to_params()
    settle(rt, host)
    assert w.mode == 2
    assert any(n.kind == "tabbar" for n in rt.nodes)
    assert node(rt, "p_part").kind in ("selector", "auto")
    assert rt.cuia("arrow_down") and w.page == 1
    assert rt.cuia("arrow_up") and rt.cuia("arrow_up") and w.page == len(tabs) - 1      # wraps
    w.to_device()
    settle(rt, host)
    assert w.mode == 0 and any(n.kind == "image" for n in rt.nodes)


def test_engine_slots_named_by_the_firmware(felucca):
    rt, host, p, shm = felucca
    w = rt.w
    w.to_params()
    w.page = [t for t, _ in w.pages()].index("ENG")
    settle(rt, host)
    e1 = node(rt, "p_e1")
    assert e1.props["label"] == "E1 WAVE"
    p.controllers_dict["p_e1"].value = 2
    assert w.p_fmt(2, p.controllers_dict["p_e1"]) == "TRI"            # the firmware's text for the value
    assert w.p_fmt(5, p.controllers_dict["p_e1"]) == "SYNC"           # another value: the value names
    # another engine: new names, the page built again
    e1i = [s for s, _, _ in shm.slots].index("p_e1")
    shm.meta = {e1i: ("E1 ALG", 0, 32, [])}
    shm.epoch = 2
    shm.slots[e1i] = ("p_e1", 0, "1")
    shm.write()
    settle(rt, host)
    assert node(rt, "p_e1").props["label"] == "E1 ALG"


def test_generic_uri_has_no_params(panel):
    rt, host, p, shm = panel
    assert rt.w.pages() == []
    assert not any(n.kind == "button" and n.props.get("label") == "PARAMS" for n in rt.nodes)


def test_zynthians_page_pick_shows_its_params_page(felucca):
    rt, host, p, shm = felucca
    w = rt.w
    ctl = host.control
    # (the fake host's pages: four controllers each, in port order: one of LFO's controllers only)
    i = next(k for k, t in enumerate(ctl.titles)
             if all(getattr(z, "group_symbol", "") == "g_lfo" for z in p.get_ctrl_screen(t)))
    ctl.select(i)
    settle(rt, host)
    tabs = [t for t, _ in w.pages()]
    assert w.mode == 2 and tabs[w.page] == "LFO"
    assert set(z.symbol for z in p.get_ctrl_screen(ctl.titles[i])) & set(rt.groups[rt.group])
    # the tabs: DEVICE, SCREEN, then the pages, bound to the view
    tb = next(n for n in rt.nodes if n.kind == "tabbar")
    assert tb.props["tabs"][:3] == ["DEV", "SCRN", "PART"] and rt.states[tb.id]["cur"] == w.view


def test_no_controller_column():
    """The panel asks zynthian for the whole width (uniwidgets API 0.7 sidebar; older ones ignore it)"""
    assert W.FM1Player.sidebar is False
    if tuple(zw.API) >= (0, 7):
        from uniwidgets.tk import make_class
        with T.tk_standin():
            assert make_class(W.FM1Player).SIDEBAR is False
