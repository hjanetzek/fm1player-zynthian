# FM1Player: FM-1 firmwares as an LV2 instrument for Zynthian

One LV2 instrument that plays FM-1 firmware **cores** (`*.fm1core`, the loadable modules of
[FM1VST](https://github.com/Quixotic7/FM1VST)) on Zynthian (Raspberry Pi 4, aarch64, Debian trixie) or any LV2 host, with a
Zynthian widget that shows the whole FM-1: the firmware's own 240 x 240 screen, its keys, buttons, knobs and LEDs, playable
by touch. Pick the firmware with the banks (one per firmware) and the patch with the presets.

Nine firmwares are supported: ChoralRoot, CoralFlower, Felucca, FMini, GR!MM, Echofield, Mutable Dreams, Vector37 and
ZEN-1 (FM1VST has recipes for about 30 more). All nine have been tested on a Zynthian.
Licence: GPL-3.0-only (`fm1core.h` is FM1VST's, GPL-3.0-only). See LICENSE and NOTICE.
For the Zynthian developers: ZYNTHIAN-DEVELOPERS.md.

The source contains no firmware: the build scripts download each firmware from its author's own repository at a pinned
commit and build it. The GitHub releases (and the zynthian package, which installs them) are built that way by the CI
workflow, with all nine cores: each release carries the cores' corresponding source (`fm1player-firmware-sources.tar.xz`,
listed with their commits in `SOURCES.txt` in the bundle), `LICENSE` and `NOTICE`.

FM1VST itself is a macOS plugin (JUCE). Its firmware cores are plain C behind a small C ABI, so this plugin loads
them directly and drives the device clock the way FM1VST's engine does (`engine/device.cpp`), with no JUCE.

## Files

| file | what |
|---|---|
| `fm1player_lv2.c` | the plugin: device clock on a worker thread, audio ring, MIDI / knob / button queue, screen to shared memory, per-core flash persistence, live firmware switching |
| `fm1core.h` | FM1VST's core ABI (ABI 5 and 6 are loaded) |
| `build.sh` | builds the firmwares you choose and the plugin bundle (runs the two scripts below, then `make bundle`) |
| `build_cores.sh` | builds ChoralRoot, CoralFlower, Felucca, FMini and GR!MM on Linux from FM1VST's recipes into `cores/` |
| `build_extra_cores.sh`, `webcore/`, `zen1core/` | build Echofield, Mutable Dreams, Vector37 and ZEN-1 from their own repositories (small adapters over their emulators / firmware apps) |
| `gen_ttl.py`, `manifest.ttl`, `fm1player.map` | the LV2 bundle description (the .ttl lists the cores found in `cores/`) |
| `widget/zynthian_widget_fm1player.py`, `widget/zynthian_widget_fm1player.html` | the Zynthian widget, a [uniwidgets](https://github.com/hjanetzek/zynwidgets) declaration (Tk and Qt UIs, uniwidgets' standalone runner): the device panel with the screen embedded; its help page. Declared in `manifest.ttl` (`zyngui:widget`) and copied into the bundle |
| `widget/zynthian_widget_fm1player_tk.py` | the screen-only Tk widget, used where uniwidgets 0.2.0 (API 0.6) isn't installed |
| `VERSION` | the plugin version (X.Y.Z; `lv2:minorVersion` / `lv2:microVersion` in the .ttl; release tags are `vX.Y.Z`) |
| `test/harness.c`, `test/test_panel.c`, `test/test_knobs.c`, `test/test_widget.py`, `test/test_device_widget.py` | host tests (`make test`; `make test-widget` for the device panel widget, with uniwidgets) |
| `.github/workflows/build.yml` | CI: builds the bundle with all the cores for x86_64 and arm64 (Debian trixie) and runs the host test on every push; publishes the `latest` prerelease (default branch) and `vX.Y.Z` releases |
| `firmware-sources.txt` | the pins: every firmware source tree (and its submodules) with its path, repository and commit |
| `tools/fetch_sources.sh`, `tools/firmware_sources.sh` | download the pinned trees (the build scripts run it); `SOURCES.txt` (from the pins, `make bundle` writes it) and the firmware source tarball of a release |
| `package/`, `tools/package_pr.py` | the zynthian package (catalog [zynthian-packages](https://github.com/zynthian/zynthian-packages), Plugins/FM1Player) and the tool that sets a release in it and sends it to the catalog |

## Install from webconf

Install the **FM1Player** package (Plugins) in webconf -> Software -> Packages: it installs the CI bundle, with the nine
firmwares, and enables the plugin. Add "FM1Player" as an instrument in a chain. To build it yourself instead, read on.

## Copy the package to the Zynthian and unpack it

On your computer, in the folder that holds `fm1player-zynthian.tar.gz` (replace `zynthian.local` with your Zynthian's
host name or IP address if it differs):

    scp fm1player-zynthian.tar.gz root@zynthian.local:/root/

Then log in to the Zynthian and unpack it in the root user's home directory:

    ssh root@zynthian.local
    cd /root
    tar xzf fm1player-zynthian.tar.gz
    cd fm1player

## Build and install on the Zynthian

Run these in the SSH session, in `/root/fm1player`.

1. Install what the build needs:

        apt update
        apt install -y build-essential cmake git lv2-dev python3-pil python3-fonttools

2. Build the firmwares and the plugin bundle (`build/fm1player.lv2`). The first build downloads each firmware from its
   own repository at a pinned commit (a few hundred MB) and runs their generators: allow some minutes on a Pi 4.
   Choose which firmwares to include; the banks list exactly the ones built:

        sh build.sh                       # all nine
        sh build.sh zen1 grimm felucca    # or only the ones you name
        sh build.sh --list                # the names: choralroot coralflower felucca fmini grimm
                                          #            echofield mutabledreams vector37 zen1

3. Install the plugin (the bundle has the widget and its help page in it):

        rm -rf /zynthian/zynthian-plugins/lv2/fm1player.lv2
        cp -r build/fm1player.lv2 /zynthian/zynthian-plugins/lv2/

4. The first time: enable the plugin in Webconf -> Engines, restart the UI, and add "FM1Player" as an instrument in a chain.

To change the set of firmwares later, run `sh build.sh` again with the names you want (it replaces what was built before),
then repeat step 3. The banks (one per firmware) are made from `cores/` when the bundle is built. Presets and saved
snapshots keep the firmware by its id (the core's file name without `.fm1core`), so adding or removing a core does not
change which firmware they load; one whose core is gone leaves the running firmware as it is. (States saved by v0.2.2
and earlier hold only the firmware's position in the alphabetical list, and are read that way.)

Cores are looked for in `$FM1_CORES`, then `<bundle>/cores`, then `~/.fm1player/cores`.

## For packagers

The firmware sources are pinned in `firmware-sources.txt`, one git tree per line: `core path repository commit` (the
firmware's own tree first, then its submodules; `fm1vst` is FM1VST, the recipes of the first five cores). To build without
git or network, put each tree the cores you build need at its `path` (e.g. GitHub's archive of `repository` at `commit`,
unpacked there or symlinked) and set `FM1_NO_FETCH=1`:

    FM1_NO_FETCH=1 sh build.sh                 # or: FM1_NO_FETCH=1 sh build.sh zen1 grimm
    make test                                  # the host harness
    make test-widget                           # the device panel widget (pytest, uniwidgets >= 0.2.0, PySide6)

Each core reports its commit from the pin file (no git data needed). `CC`, `CPPFLAGS`, `CFLAGS` and `LDFLAGS` are honoured by
the plugin and the cores (distribution hardening). `make bundle` writes `SOURCES.txt` (the trees of the cores built, from the
pin file) into the bundle; a `SOURCES.txt` in the top folder is copied instead. Without `FM1_NO_FETCH`, the build scripts
fetch each pinned commit (`tools/fetch_sources.sh`) unless the tree is already at it.

## Playing it

The firmware and its patch are a **bank** and a **preset** (one bank per firmware; LV2 state, so snapshots keep them).
Changing the firmware saves the old core's flash and powers the new one on (a second or two of silence).

The controls on Zynthian's pages: Level, Notes as keys, Select, Algorithm, Knob 1..4, and the 14 buttons (Btn FX .. OCT+).

- **Notes as keys**: off (default): MIDI goes to the firmware's own MIDI input, as on the unit over USB (its NOTES IN setting
  decides what notes do). On: notes 53..79 (F3..G5) press the panel's 27 keys with their velocity.
- **Level**: the MASTER pot. **Select, Knob 1..4, Algorithm**: the panel's endless knobs as ports 0..127 (default 64); each
  *change* of a port turns the knob that many detents (up = clockwise). The ports wrap: 127 -> 0 is one more detent, so a
  widget can turn a knob without end (on Zynthian's page a port stops at its end: turn it back).
- **Btn FX .. OCT+**: the 14 buttons; a 0 -> 1 change presses the button for 60 ms of device time.
- Sounds and settings the firmware saves live in `~/.fm1player/<core>/flash.bin` (`$FM1_DATA` to move them).

**The device panel** (the widget's DEVICE view, see its help page): the whole unit with the screen embedded; touch plays the
keys (several at once), holds buttons as long as a finger stays (FX + a black key, EDIT + a white key, a held SAVE), turns
the knobs and shows every LED. It drives the panel ports, which are kept off Zynthian's pages (`pprops:notOnGUI`) and are
there for any controller mapping too:

- `key_00` .. `key_26` (Key F3 .. Key G5): 0 = up, 1..127 = held with that velocity.
- `hold_fx` .. `hold_oct_up` (Hold FX .. Hold OCT+): the button is held while the port is 1.
- `presets`: the PRESETS knob, relative and wrapping as the other knobs (the patch number the plugin keeps follows it).

Several buttons and keys changed in the same audio period reach the firmware buttons first, so "a button held, then a key"
keeps its order.

## Limits

- One instance per process (cores keep their state in C globals). Zynthian runs each chain's plugin in its own process, so
  several chains work, each with its own firmware.
- Zynthian's controllers are the fixed ports above; FM1VST's per-firmware parameter maps (named, absolute values) are not exposed.
- A firmware may legitimately show an empty screen (ChoralRoot's chord view with nothing held is black).
- The audio ring keeps about 35 ms ahead, on top of the host's period.
- The firmware's MIDI output (what the unit sends to a computer) is not forwarded.
- Echofield and Mutable Dreams run their fm1-base browser emulator natively, Vector37 its FM-1 panel simulation (its author
  calls the FM-1 mode experimental) and ZEN-1 its firmware app behind a small platform layer. For Echofield and Mutable
  Dreams a saved item larger than 3840 bytes is not kept, and Mutable Dreams' Bluetooth is not available.
