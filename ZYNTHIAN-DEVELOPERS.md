# FM1Player: notes for the Zynthian developers

Copyright (C) 2026 Ronald Summers and contributors. GPL-3.0-only (LICENSE, NOTICE).

## What it is

An LV2 instrument (`urn:fm1player:lv2`) that plays the firmwares of the M-VAVE FM-1 (an open-hardware-style 27-key FM
synth with a 240 x 240 screen) as loadable modules, and a Zynthian widget that shows the running firmware's own screen.
The firmware cores are built from their authors' repositories (twenty-three are supported: CoralFlower, Felucca,
FMini, GR!MM, Frodhes, GHOULBOX, JIANT FM, Mini-Tone, OberVave, Skiff, Echofield, Mighty Arp, Mutable Dreams,
Vector37, ZEN-1, DUB-1, FoMni-1, AMB-1, and the gated ChoralRoot, Melodee, SLOOP, X0X and LOOM-8, whose licence is
not settled: `FM1_GATED=0` leaves them out of the public builds and packages, personal builds have them; README.md
lists each one's authors and licence); a bank (LV2 state) selects one, and it can be changed while
playing.

## What is in the package

| File | |
| --- | --- |
| `fm1player_lv2.c`, `fm1player.map`, `Makefile`, `manifest.ttl`, `gen_ttl.py` | the plugin; `gen_ttl.py` writes `fm1player.ttl` from the cores found in `cores/` (one bank per core, its patches as presets; the banks and presets are declared in `manifest.ttl` too, which lilv 0.28 needs) |
| `widget/zynthian_widget_fm1player.py`, `widget/zynthian_widget_fm1player.html` | the widget, a uniwidgets declaration (API 0.6: zynthian's Tk and Qt UIs; it falls back to `zynthian_widget_fm1player_tk.py`, the screen-only `zynthian_widget_base` subclass, without uniwidgets), and its help page, copied into the plugin bundle and declared in its `manifest.ttl` (`zyngui:widget`, apiVersion 1, `zyngui:help`). The bundle's own widget, so zynthian needs no tie-break between widgets |
| `.github/`, `tools/`, `package/`, `VERSION` | CI build and releases (with the cores but the gated ones, and their sources), the zynthian package (Plugins/FM1Player) |
| `build.sh`, `build_cores.sh`, `patches/` | download the firmwares at pinned commits and build each as a `*.fm1core` module with FM1VST's recipes (`patches/`: fixes for the native 64-bit build, applied to a copy) |
| `firmware-sources.txt` | the pins (`core path repository commit` per source tree and submodule): what the build scripts fetch (`tools/fetch_sources.sh`), what `SOURCES.txt` lists; with `FM1_NO_FETCH=1` the scripts use trees already at those paths, no git (packagers: README, "For packagers") |
| `fm1core.h` | FM1VST's core interface (ABI 5 / 6, with its optional module symbols), unchanged |
| `test/` | a host harness (loads the .so as an LV2 host would, plays and switches firmwares, checks audio and the published screen), a pass over every core (`test_cores.c`: boots, screen, a note sounds; prints each one's CPU cost) and the widget tests |

No firmware source and no binaries are in the source tree. The CI releases of zynthian/fm1player (installed by the
zynthian package) do contain the built cores (not the gated ones: `FM1_GATED=0`), with their corresponding source
(`fm1player-firmware-sources.tar.xz` in each release, `SOURCES.txt` in the bundle), `LICENSE` and `NOTICE`.

## How it works

- One plugin instance per process (a core's state is static); Zynthian runs each chain's plugin in its own jalv process.
- A worker thread drives the device clock (1 ms ticks, a screen frame every 15 ms, audio in 128-frame blocks at 44.1 kHz) and
  feeds an audio ring that `run()` reads, resampling linearly when the host rate differs. `run()` itself does no
  firmware work, so its cost does not depend on the firmware.
- The screen is published to `/dev/shm/fm1player_<pid>` (`$FM1_SHM_DIR/fm1player_<pid>` when that is set: the tests use it where `/dev/shm` isn't writable, e.g. in sandboxed package builds) (mode 0644, so a UI running as another user can read it: it carries
  only the screen and the panel's lights; a sequence counter around the pixels, RGB888), with the panel block after the
  pixels (below); the widget maps it.
- Control ports: Level, Notes as keys, the six endless knobs on Zynthian's pages (Select, Algorithm, Knob 1..4) as *relative*
  ports (a change of value = that many detents, wrap-aware: 127 -> 0 is +1), and 14 button ports (a rising edge presses).
  The firmware and patch are LV2 state (banks / presets), not ports. The device panel's ports, `pprops:notOnGUI`: `presets`
  (relative), `hold_*` (14 momentary buttons), `key_00` .. `key_26` (0 up, 1..127 held with that velocity).
- Each firmware's flash image is kept in `~/.fm1player/<id>/flash.bin`.
- **A firmware's own URI with its parameters** (`urn:fm1player:felucca`, `fm1params.h`): the same binary, the firmware
  fixed, the generic URI's ports and then the core's Tier 2 parameter map (`fm1core.h` `fm1param_t`) as ports. One slot per
  map entry that isn't `FM1P_HIDDEN` (Felucca 1.6.1: 73), the `Part` selector first: `<sym>` (input, the entry's range,
  enumerations as scale points, `pg:group` per device page) and `<sym>_val` (output: the firmware's value, read every
  device frame); the engine-dependent entries (`FM1P_META`, Felucca's E1..E8: `p_e1`..`p_e8`, named "Engine 1..8" in the
  TTL) also `<sym>_min` / `<sym>_max` (the range now). Symbols: `p_` + the entry's name (`p_env_filter`,
  `p_mod_1_source`). A port's change is written to the firmware with the entry's `set()` at its event time; during a
  power-on or while a patch is being reached it waits. The LV2 state keeps the values (`#params`, `sym=value` lines,
  restored after the patch). `gen_ttl.py` writes `fm1player_<id>.ttl` from the .so's own slot list
  (`fm1player_params_describe()`), so the TTL and the plugin agree. Felucca's bank and presets apply to both URIs.
- **zynthian and the read-back**: the parameters change on the firmware's side too (its panel, a patch, the Part
  selector). zynthian-ui's *value followers* (branch fm1-params, an extension of riban's dynamic range: a control `<sym>`
  with a `<sym>_val` output and no `<sym>_set` trigger) make the controller follow `<sym>_val`, `_min` / `_max` its
  range; its sends go to `<sym>` itself (an edge is made when the port holds the value already). Without that
  extension the controllers show what was last written (the firmware still plays right; the widget's value texts
  come from the shared memory).
- Events are timestamped: everything `run()` queues (MIDI, port changes, clock) carries the device sample it is due at
  (`fp_ar` at frame 0 + the frame offset at 44.1 kHz + a fixed FP_LAT: the firmware's ring + 9.0 ms, 26.3 ms for most,
  42.6 ms for ZEN-1; Low 7.8 ms), and the worker applies it before that device ms. The ring (AR_TARGET) is the
  firmware's base (measured at the Duet's period, 256 frames at 48 kHz) plus the host period's excess over that: the
  period from the buf-size options at instantiate and the largest `n` run() sees (FP_LAT follows: 42.3 ms at 1024).
  So the latency is fixed and the jitter at most 1 ms (before: a period plus the worker's bursts).
- `clock` (Off / Transport / MIDI in, default Transport) is an enumerated control port. Transport makes 24-ppqn MIDI clock
  plus FA / FB / FC / F2 from `time:Position`, which jalv writes into every atom input on each transport change (the
  `midi_in` port also declares `atom:supports time:Position` for other hosts); the plugin extrapolates between them. So
  chains follow zynseq's tempo and play state without any zynthian change (zynmidirouter drops F8, and `zynseq:clock` is
  only routed to MIDI outputs). For Felucca the plugin sets its CLK = USB through its editor SysEx (FMini 2.6.0 keeps its own MIDI CLOCK setting, which overrides it). Which
  firmware follows what, and what the user sets by hand: README.md, "Clock".
- MIDI channels pass through unchanged. Multitimbral by channel: Felucca, GR!MM, GHOULBOX (4 tracks on 1-4), JIANT FM,
  Mini-Tone, Skiff, Mutable Dreams (6 on 1-6), ChoralRoot (Chord / Bass on 1 / 2); OberVave's 4 tracks take the selected
  track from every channel by default; the rest play on every channel. The table and how to play the tracks from zynthian chains (Engine channel, a chain on ALL,
  empty MIDI chains for pad columns): README.md, "MIDI channels".

## Licensing, for an image

Every firmware stays under its own licence (NOTICE lists them; all are GPL-3.0-only or GPL-compatible: MIT, MPL-2.0,
Apache-2.0, BSD, GPL-2.0-or-later, CC0, SIL OFL fonts). A built core is GPL-3.0-only as a whole, which Zynthian's GPL-2.0-or-later code can be
combined with. If an image ships built cores, it becomes the distributor of them: carry the source (or a written offer), the
licence texts and the notices for each firmware that is included. The firmware trees contain them (LICENSE, LICENSING.md,
LICENSES/). Trademarks (FM-1, Felucca, Mutable Instruments, DX7) are their owners'.

## Suggestions for including it

1. **Build at image time, pinned.** Build the plugin and the chosen cores when the image is made, from the commits in
   `firmware-sources.txt` (`FM1_NO_FETCH=1` builds from source archives placed at its paths, offline), and decide which cores to include (`sh build.sh zen1 felucca ...`). A smaller
   default set with the rest optional keeps the image and the licence notices small. Moving a pinned commit is a deliberate
   step: these firmwares change often. The core ABI is versioned, so a mismatch is detected at load.
2. **Snapshots.** The biggest gap: a firmware's own sounds and settings live in `~/.fm1player/` and are not part of a Zynthian
   snapshot. Moving the data under Zynthian's user-data folder and adding the LV2 state extension would let snapshots
   restore them.
3. **Controller pages.** The ports are listed in a fixed order (`gen_ttl.py`): Level, Notes as keys, the six knobs, the 14
   buttons; the panel ports are hidden from the pages (`pprops:notOnGUI`).
4. **Real-time.** The worker thread has no real-time priority or CPU affinity yet; this is worth tuning on a Pi 4 with the
   heavier firmwares (Mutable Dreams, Echofield).
5. **More than one instance** would need a private copy of the core's module per instance (what FM1VST does).
6. **Linux build upstream.** The cores build on Linux with two small changes to FM1VST's recipes (a linker version script
   for the exported symbols instead of the macOS exported-symbol flags, and a no-op `os/lock.h`); `build_cores.sh` applies them to a copy. Upstreaming
   them would remove the patching.
7. **Not carried over:** MIDI out, Mutable Dreams' Bluetooth.
   Mutable Dreams' extra output channels (fm1core.h aout1); clock for OberVave and GR!MM (FM1VST's native glue).

## What has and has not been tested

- On a real Zynthian (Raspberry Pi 4, aarch64, Debian trixie): the plugin and widget, built on the device, with the first
  nine firmwares at their versions before the FM1VST update of 2026-12-13 (the current pins: x86-64 only so far);
  reported working by the author. Frodhes, GHOULBOX, JIANT FM, Mini-Tone, OberVave, Skiff, Mighty Arp, DUB-1, FoMni-1,
  AMB-1, Melodee, SLOOP, X0X and LOOM-8 are tested on x86-64 only so far (below).
- On x86-64 Linux: the host harness (all the cores in one clean build: screen, audio, live firmware switching, no NaNs,
  few underruns) and `test_cores` (each core boots, publishes its screen and sounds). CPU per core while two notes play, on
  a Ryzen Threadripper 3960X (one core = 100 %): 1 to 3 % for most (the seven added last: 0.9 to 2.1 %), JIANT FM 3.4 %, ZEN-1 4 %; expect several times that on a
  Pi 4.
- Clock and event timing: `test/test_clock.c` (mock core, in `make test`); `test/core_clock.c` runs a real core with the
  plugin's clock packets (Felucca follows 120 -> 150 BPM; FMini 2.6.0 only with its MIDI CLOCK set to USB by hand). Not yet tried in a zynthian chain
  with zynseq playing.
- Not tested: CPU load limits of the heavier firmwares under a busy chain, other Zynthian versions than the author's, and a
  real FM-1. Vector37's FM-1 mode is described by its author as experimental.

## The shared memory file

`/dev/shm/fm1player_<pid of the plugin's process>`, written by the plugin's worker thread every 16 ms of device time when
the screen or the panel changed (else once a second). Little endian. The screen's pixels are converted at that rate only
while a reader shows them, else once a second: a reader that shows the screen bumps the header's reader word (offset 24)
at least once a second (the widgets: every 0.25 s while their screen is drawn); the plugin treats a word that moved in
the last 2 s as "shown". The file is created 0644: a reader of another user can't write it and gets a frame a second.
Only the rows that changed are converted.

| offset | | |
|---|---|---|
| 0 | `u32` magic `FMP1`, `u32` version 1, `u32` seq, `u16` w, `u16` h, `u32` format (1 = RGB888), `u32` features (bit 0: the panel block follows the pixels; bit 1: the params block follows it), `u32` reader (written by readers: any change = the screen is shown), 4 bytes 0 | header, 32 bytes |
| 32 | w x h x 3 bytes | the screen, RGB888 |
| 172832 | the panel block (`FMPB`, below) | when features bit 0 is set |
| 173344 | the params block (`FMPR`, below) | when features bit 1 is set (a firmware's URI) |

`seq` is odd while the plugin writes: a reader copies what it needs and keeps the copy only if `seq` is even and unchanged
after the copy. A reader of version 1 that checks only `32 + w * h * 3 <= size` keeps working with the longer file.

The panel block (`fm1player_lv2.c`, `fp_panel_t`), version 1, 512 bytes:

| offset | type | |
|---|---|---|
| 0 | `u32` magic `FMPB`, `u32` version 1, `u32` size (512) | |
| 12 | `u8 led_key[27]` | each key's LED 0..255 (OFF 0, FAINT 12, DIM 40, MID 96, LIT 255; any level allowed), through the core's keymap |
| 39 | `u8 led_btn[14]` | each button's LED, FX SEL ENV LFO EDIT GLO HOME SAVE ARP SEQ PLAY REC OCT- OCT+ |
| 53 | `u8 led_play_green` | PLAY's green LED |
| 54 | `u8 flags` | bit 0 a firmware runs, bit 1 it halted, bit 2 Notes as keys on |
| 56 | `u32 keys_held`, `u32 buttons_held` | what the firmware sees held (ports, MIDI as keys, taps); buttons in the order above |
| 64 | `i32 enc_turns[7]` | detents given since power-on: SELECT ALGORITHM PRESETS K1 K2 K3 K4 |
| 92 | `i32 master` | MASTER, 0..1023 |
| 96 | `u32 label_epoch` | moves when a caption below changed |
| 100 | `char firmware_id[32]`, `char firmware_name[32]` | `choralroot`, `ChoralRoot` |
| 164 | `char button_names[14][12]` | the firmware's own button labels |
| 332 | `char knob_caption[8][20]` | what each knob controls on this screen (SELECT .. K4, MASTER): a parameter name, "" for navigation |
| 492 | `u32 boots` | counts power-ons (firmware switch, reboot): a reader lets go of what it latched |

The params block (`fm1params.h`), version 1, 16384 bytes, written with the panel block (a firmware's URI only):

| offset | type | |
|---|---|---|
| 0 | `u32` magic `FMPR`, `u32` version 1, `u32` size (16384) | |
| 12 | `u32 label_epoch` | moves when the META slots' names, ranges or value names may have changed |
| 16 | `u32 nslots`, `u32 nmeta`, `u32 boots`, `u32 flags` | the slots (the parameter ports, in port order), the META slots; flags bit 0: the values are the firmware's (it is up) |
| 32 | 160 x 64 bytes: `i32 value`, `char sym[32]`, `char text[28]` | each slot: its value, its port symbol, the firmware's text for the value (`"355 Hz"`, `"1/8"`) |
| 10272 | 8 x 328 bytes: `u16 slot`, `u8 flags`, `u8 nnames`, `i32 min`, `i32 max`, `char name[24]`, `char names[24][12]` | each META slot: its index, flags bit 0 an enumeration, its name now (`"E5 CUT"`), its range, its value names |
