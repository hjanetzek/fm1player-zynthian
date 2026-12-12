# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Ronald Summers and contributors
# Tests zynthian_widget_fm1player_tk.py (the screen-only widget, used without uniwidgets) against the REAL zynthian_widget_base.py, with tkinter stubbed (no display here),
# reading live frames from the plugin while the host harness plays it.
#   python3 -I test_widget.py PATH/TO/zynthian-ui [harness-binary]
import importlib.util, os, subprocess, sys, time, types

ui = sys.argv[1]
harness = sys.argv[2] if len(sys.argv) > 2 else "./harness"
fails = 0
def check(c, msg):
    global fails
    print(("  ok   " if c else "  FAIL ") + msg)
    fails += 0 if c else 1

# ---- stubs: tkinter, PIL.ImageTk, zyngui.zynthian_gui_config
class Canvas:
    def __init__(s, *a, **k): s.items = {}; s.n = 0
    def grid(s, **k): pass
    def configure(s, **k): s.cfg = k
    def create_image(s, x, y, **k): s.n += 1; s.items[s.n] = {"x": x, "y": y, **k}; return s.n
    def create_text(s, x, y, **k): s.n += 1; s.items[s.n] = {"x": x, "y": y, **k}; return s.n
    def coords(s, i, x, y): s.items[i].update(x=x, y=y)
    def itemconfig(s, i, **k): s.items[i].update(k)
    itemconfigure = itemconfig
class Frame:
    def grid(s, **k): pass
    def __init__(s, master=None, **k): s.master = master
    def bind(s, *a): pass
tk = types.ModuleType("tkinter"); tk.Frame = Frame; tk.Canvas = Canvas; tk.CENTER = "center"; tk.HIDDEN = "hidden"
sys.modules["tkinter"] = tk
class Photo:
    pastes = 0
    def __init__(s, img): s.img = img
    def paste(s, img): s.img = img; Photo.pastes += 1
from PIL import Image
itk = types.ModuleType("PIL.ImageTk"); itk.PhotoImage = Photo
sys.modules["PIL.ImageTk"] = itk; Image.ImageTk = itk
import PIL; PIL.ImageTk = itk
zyngui = types.ModuleType("zyngui"); zyngui.__path__ = []
cfg = types.ModuleType("zyngui.zynthian_gui_config")
cfg.color_bg = "#000"; cfg.color_tx_off = "#ccc"; cfg.font_family = "Audiowide"; cfg.zyngui = None
sys.modules["zyngui"] = zyngui; sys.modules["zyngui.zynthian_gui_config"] = cfg; zyngui.zynthian_gui_config = cfg
def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path); m = importlib.util.module_from_spec(spec)
    sys.modules[name] = m; spec.loader.exec_module(m); return m
base = load("zyngui.zynthian_widget_base", os.path.join(ui, "zyngui", "zynthian_widget_base.py")); zyngui.zynthian_widget_base = base
here = os.path.dirname(os.path.abspath(__file__))
w = load("zynthian_widget_fm1player_tk", os.path.join(here, "..", "widget", "zynthian_widget_fm1player_tk.py"))

# ---- a fake control view (parent) and processor
class Parent:
    main_frame = object(); wide = True; layout = {"rows": 4}
class Proc:
    class engine: proc = types.SimpleNamespace(pid=1)
proc = Proc()

check(w.MULTI_INSTANCE is True, "MULTI_INSTANCE (one widget per chain)")
check(hasattr(w, "zynthian_widget_fm1player_tk"), "class name equals the module name (the loader's getattr)")
wd = w.zynthian_widget_fm1player_tk(Parent())
wd.set_processor(proc)
check(wd.reader.mm is None, "no frame file for pid 1: not mapped, no crash")
wd.on_size(types.SimpleNamespace(width=400, height=240))
check(wd.side == 240, "square side is the smaller dimension (%d)" % wd.side)

# default placement, as the original ZEN-1 widget: the widget does not override grid() and takes its rows from the layout
check(not hasattr(w.zynthian_widget_fm1player_tk, "grid") or w.zynthian_widget_fm1player_tk.grid is Frame.grid if hasattr(Frame, "grid") else True, "grid() is the Frame's own (the control view places it)")
wd.on_size(types.SimpleNamespace(width=500, height=300))
check(wd.side == 300, "resized: side %d" % wd.side)
h = subprocess.Popen([harness, "../fm1player.so"], cwd=os.path.join(here), stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=dict(os.environ, FM1_DATA="/tmp/fp_widget_test"))
proc.engine.proc = types.SimpleNamespace(pid=h.pid)
t0 = time.time(); seqs = set(); drawn = 0; maxc = 0
wd.attach_try = 0
while time.time() - t0 < 6.0:
    wd.refresh_gui()
    if wd.reader.last_seq > 0: seqs.add(wd.reader.last_seq)
    if wd.photo is not None and wd.reader.last_seq not in seqs - {wd.reader.last_seq}: maxc = max(maxc, len(set(wd.photo.img.getdata())))
    time.sleep(0.05)
check(wd.reader.mm is not None, "attached to /dev/shm/fm1player_<pid> after the plugin started (pid changed under the widget)")
check(len(seqs) >= 3, "%d distinct frames read in 6 s" % len(seqs))
check(wd.photo is not None and wd.photo.img.size == (300, 300), "photo scaled to 300x300: " + str(wd.photo.img.size if wd.photo else None))
check(maxc > 8, "a frame with content was painted (%d distinct colours at most; a firmware may show a black screen at times)" % maxc)
check(Photo.pastes > 0, "later frames update the photo in place (%d pastes)" % Photo.pastes)
check(wd.widget_canvas.items[wd.text_item].get("state") == "hidden", "the starting text is hidden once frames arrive")
h.wait(timeout=30)
print("FAILED" if fails else "all widget checks passed")
sys.exit(1 if fails else 0)
