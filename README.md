# FM1Player: FM-1 firmwares as an LV2 instrument for Zynthian

One LV2 instrument that plays FM-1 firmware **cores** (`*.fm1core`, the loadable modules of
[FM1VST](https://github.com/Quixotic7/FM1VST)) on Zynthian (Raspberry Pi 4, aarch64, Debian trixie) or any LV2 host, with a
Zynthian widget that shows the whole FM-1: the firmware's own 240 x 240 screen, its keys, buttons, knobs and LEDs, playable
by touch. Pick the firmware with the banks (one per firmware) and the patch with the presets.

Twenty-three firmwares are supported (the table below; FM1VST has recipes for many more). The first nine have been tested
on a Zynthian (at their versions before the FM1VST update of 2026-12-13); the others (Frodhes, GHOULBOX, JIANT FM,
Mini-Tone, OberVave, Skiff, Mighty Arp; DUB-1, FoMni-1, AMB-1, Melodee, SLOOP, X0X, LOOM-8) so far only with the host
tests. Five of them are **gated** (ChoralRoot, Melodee, SLOOP, X0X, LOOM-8): their licence is not settled (see
"Gated firmwares"); they are left out of the public builds and packages, and built in personal builds.
Licence: GPL-3.0-only (`fm1core.h` is FM1VST's, GPL-3.0-only). See LICENSE and NOTICE.
For the Zynthian developers: ZYNTHIAN-DEVELOPERS.md.

The source contains no firmware: the build scripts download each firmware from its author's own repository at a pinned
commit and build it. The GitHub releases (and the zynthian package, which installs them) are built that way by the CI
workflow, with all the cores but the gated ones: each release carries the cores' corresponding source
(`fm1player-firmware-sources.tar.xz`, listed with their commits in `SOURCES.txt` in the bundle), `LICENSE` and `NOTICE`.

FM1VST itself is a macOS plugin (JUCE). Its firmware cores are plain C behind a small C ABI, so this plugin loads
them directly and drives the device clock the way FM1VST's engine does (`engine/device.cpp`), with no JUCE.

## Files

| file | what |
|---|---|
| `fm1player_lv2.c` | the plugin: device clock on a worker thread, audio ring, MIDI / knob / button queue, screen to shared memory, per-core flash persistence, live firmware switching |
| `fm1core.h` | FM1VST's core ABI, its header as FM1VST has it (ABI 5 and 6 are loaded) |
| `build.sh` | builds the firmwares you choose and the plugin bundle (runs the two scripts below, then `make bundle`) |
| `build_cores.sh` | builds them on Linux from FM1VST's recipes (`core-glue/*/core_*.cmake`) into `cores/` |
| `patches/<tree>/*.patch` | fixes a firmware tree needs for the native 64-bit build, applied by `build_cores.sh` on a copy (each meant for upstream): `fm1-loom` (LOOM-8's pool sizes) |
| `gen_ttl.py`, `manifest.ttl`, `fm1player.map` | the LV2 bundle description (the .ttl lists the cores found in `cores/`) |
| `widget/zynthian_widget_fm1player.py`, `widget/zynthian_widget_fm1player.html` | the Zynthian widget, a [uniwidgets](https://github.com/hjanetzek/zynwidgets) declaration (Tk and Qt UIs, uniwidgets' standalone runner): the device panel with the screen embedded; its help page. Declared in `manifest.ttl` (`zyngui:widget`) and copied into the bundle |
| `widget/zynthian_widget_fm1player_tk.py` | the screen-only Tk widget, used where uniwidgets 0.2.0 (API 0.6) isn't installed |
| `VERSION` | the plugin version (X.Y.Z; `lv2:minorVersion` / `lv2:microVersion` in the .ttl; release tags are `vX.Y.Z`) |
| `test/harness.c`, `test/test_cores.c`, `test/test_panel.c`, `test/test_knobs.c`, `test/test_widget.py`, `test/test_device_widget.py` | host tests (`make test`; `make test-widget` for the device panel widget, with uniwidgets) |
| `.github/workflows/build.yml` | CI: builds the bundle with all the cores but the gated ones (`FM1_GATED=0`) for x86_64 and arm64 (Debian trixie) and runs the host test on every push; publishes the `latest` prerelease (default branch) and `vX.Y.Z` releases |
| `firmware-sources.txt` | the pins: every firmware source tree (and its submodules) with its path, repository and commit |
| `tools/fetch_sources.sh`, `tools/firmware_sources.sh` | download the pinned trees (the build scripts run it); `SOURCES.txt` (from the pins, `make bundle` writes it) and the firmware source tarball of a release |
| `package/build-arch.sh`, `package/build-apk.sh` | build an Arch package (makepkg) or a Nura / postmarketOS package (abuild, on the device) yourself: see "Build your own package" |
| `package/`, `tools/package_pr.py` | the zynthian package (catalog [zynthian-packages](https://github.com/zynthian/zynthian-packages), Plugins/FM1Player) and the tool that sets a release in it and sends it to the catalog |

## The firmwares

Each keeps its own licence (NOTICE has the details and the third-party parts); a built core is GPL-3.0-only as a whole.

| bank (id) | by | source | licence |
|---|---|---|---|
| CoralFlower (`coralflower`) | FicusFicusov | FicusFicusov/CoralFlower (FM1VST recipe) | GPL-3.0-only |
| Felucca (`felucca`) | Leo Kuroshita, Hügelton Instruments | hugelton/Felucca (FM1VST recipe) | GPL-3.0-only |
| FMini (`fmini`) | ruppert | ruppert/fmini-1 (FM1VST recipe) | GPL-3.0-only |
| GR!MM (`grimm`) | GRiMMBIENT | GRiMMBIENT/grimm (FM1VST recipe) | GPL-3.0-only |
| Frodhes (`frodhes`) | Leonardo Mirabal | leonardoMirabal/frodhes (FM1VST recipe) | GPL-3.0-only |
| GHOULBOX (`ghoulbox`) | Jason Persinger | jasonpersinger/ghoulbox-fm1-dungeon-synth (FM1VST recipe) | GPL-3.0-only |
| JIANT FM (`jiant`) | juanjiant-bit | juanjiant-bit/JIANT (FM1VST recipe) | GPL-3.0-only |
| Mini-Tone (`minitone`) | Stephane Schmitz | eldontyrellcorp/Mini-Tone (FM1VST recipe) | GPL-3.0-only |
| OberVave (`obervave`) | zvenson | zvenson/obervave (FM1VST recipe) | GPL-3.0-only |
| Skiff (`skiff`) | illuminus5 | illuminus5/skiff (FM1VST recipe) | GPL-3.0-only |
| Echofield (`echofield`) | Philip Bos | Philip-Bos/echofield-fm1 (FM1VST recipe, fm1-base app) | MIT; fm1-base MPL-2.0 |
| Mighty Arp (`mightyarp`) | Nick Culbertson (Moby Pixel) | NickCulbertson/FM1-Mighty-Arp (FM1VST recipe, fm1-base app) | MPL-2.0 |
| Mutable Dreams (`mutabledreams`) | kidbee85-beep | kidbee85-beep/mutable-dreams (FM1VST recipe, fm1-base app) | GPL-3.0-only |
| Vector37 (`vector37`) | genkigenki | genkigenki/Vector37 (FM1VST recipe) | GPL-3.0-only |
| ZEN-1 (`zen1`) | aceyprime | aceyprime/zen-1 (FM1VST recipe) | GPL-3.0-only |
| DUB-1 (`dub`) | Santiago Beguería | sbegueria/fm1-dub 1.6.0 (FM1VST recipe) | GPL-3.0-only |
| FoMni-1 (`fomni`) | Charles Vestal | charlesvestal/fm1-fomni 0.5.1 (FM1VST recipe) | GPL-3.0-only |
| AMB-1 (`amb`) | Charles Vestal | charlesvestal/fm1-amb 1.3.3 (FM1VST recipe, fm1-base app) | MPL-2.0; fm1-base MPL-2.0 |
| ChoralRoot (`choralroot`), **gated** | Quixotic7 | Quixotic7/ChoralRootFM1 (FM1VST recipe) | GPL-3.0-only; Casio CZ-1 tones and Prophet-5 programs as sound data |
| Melodee (`melodee`), **gated** | keremimo | keremimo/melodee 1.6.1 (FM1VST recipe) | GPL-3.0-only; Casio CZ-1 tones and Prophet-5 programs as sound data |
| SLOOP (`sloop`), **gated** | isod89 | isod89/sloop-fm1 2.8.5 (FM1VST recipe) | GPL-3.0-only; the Hügelton icon atlas: all rights reserved |
| X0X (`x0x`), **gated** | Charles Vestal | charlesvestal/fm1-x0x 1.3.1 (FM1VST recipe) | GPL-3.0-only; 909 cymbal samples of unclear origin |
| LOOM-8 (`loom`), **gated** | Charles Vestal | charlesvestal/fm1-loom 0.22.1 (FM1VST recipe, fm1-base app) | GPL-3.0-only; the same 909 cymbals |

The Felucca-based ones (FMini, GHOULBOX, JIANT FM, Mini-Tone, Skiff, Melodee, SLOOP) and ChoralRoot build on Felucca by
Leo Kuroshita; OberVave and Frodhes on Dinghy by zvenson; DUB-1, FoMni-1, X0X and ZEN-1 on Felucca's platform layer
(FM1VST's plat glue); AMB-1, LOOM-8, Echofield, Mighty Arp and Mutable Dreams on fm1-base by Charles Vestal. The
repositories are on GitHub; the pinned commits are in `firmware-sources.txt`.

### Gated firmwares

ChoralRoot, Melodee, SLOOP, X0X and LOOM-8 compile in third-party content whose licence is not settled. They are left
out of the public builds: the CI artifacts and releases, the zynthian package and the distribution packages
(`FM1_GATED=0`). Personal builds (a plain `sh build.sh`, `package/build-arch.sh`, `package/build-apk.sh`) build them.
FM1VST gates SLOOP, X0X and LOOM-8 too: it hosts them only as the authors ship them, never bundled. They may be
removed, or their status may change:

- **ChoralRoot** (`choralroot`): the code is GPL-3.0-only, but its CZ-1 and PROPHET engines compile in Casio's CZ-1
  preset tones and Sequential's Prophet-5 / 10 factory programs as sound data ("for CZ-1 / Prophet-5
  compatibility"). Its LICENSING.md says the rights stay with Casio and Sequential; no licence from either is stated.
- **Melodee** (`melodee`): the same: its CZ and PROPHET engines compile in the CZ-1 preset tones and the Prophet-5 / 10
  factory programs, the rights staying with Casio and Sequential.
- **SLOOP** (`sloop`): the code is GPL-3.0-only, but the firmware compiles in Hügelton Instruments' icon atlas
  (`assets/icons.png`), all rights reserved. Its LICENSING.md gives a GPL section 7 permission to convey the
  combination under terms for the assets that are not published yet.
- **X0X** (`x0x`): it compiles in 909 hi-hat, ride and crash samples (`assets/909`). LICENSING.md says they come "from
  ER-99 via 9W9", GPL-3.0. Whether ER-99 recorded them or took them from the TR-909's cymbal ROM is not stated.
- **LOOM-8** (`loom`): since 0.14 it builds in the same 909 cymbals. It is pinned at 0.22.1, the newest version
  FM1VST has a recipe for. Upstream is at 0.35.

`firmware-sources.txt` marks them with `#gated <core> <reason>` lines. To leave them out, use
`FM1_GATED=0 sh build.sh` or `sh build.sh --no-gated`: `--list` then omits them, and naming one is an error.
`sh build.sh --gated` lists them. Their pin lines stay in the file, and `SOURCES.txt` lists only the trees of the
cores that were built.

## Install from webconf

Install the **FM1Player** package (Plugins) in webconf -> Software -> Packages: it installs the CI bundle, with the
firmwares (not the gated ones), and enables the plugin. Add "FM1Player" as an instrument in a chain. To build it
yourself instead (all the firmwares), read on.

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
        apt install -y build-essential cmake git patch lv2-dev python3-pil python3-fonttools python3-numpy

2. Build the firmwares and the plugin bundle (`build/fm1player.lv2`). The first build downloads each firmware from its
   own repository at a pinned commit (a few hundred MB) and runs their generators: allow some minutes on a Pi 4.
   Choose which firmwares to include; the banks list exactly the ones built:

        sh build.sh                       # all of them
        sh build.sh zen1 grimm felucca    # or only the ones you name
        sh build.sh --no-gated            # all but the gated ones (as the public builds; or FM1_GATED=0)
        sh build.sh --list                # the names: choralroot coralflower felucca fmini grimm frodhes
                                          #            ghoulbox jiant minitone obervave skiff
                                          #            echofield mightyarp mutabledreams vector37 zen1
                                          #            dub fomni amb melodee sloop x0x loom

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
firmware's own tree first, then its submodules; `fm1vst` is FM1VST, the recipes of the cores under `fm1vst-src/`). To build without
git or network, put each tree the cores you build need at its `path` (e.g. GitHub's archive of `repository` at `commit`,
unpacked there or symlinked) and set `FM1_NO_FETCH=1`:

    FM1_NO_FETCH=1 FM1_GATED=0 sh build.sh     # without the gated firmwares (sh build.sh --gated): the
                                               # trees of their pin lines are then not needed
    FM1_NO_FETCH=1 sh build.sh                 # all of them; or: FM1_NO_FETCH=1 sh build.sh zen1 grimm
    make test                                  # the host harness
    make test-widget                           # the device panel widget (pytest, uniwidgets >= 0.2.0, PySide6)

Each core reports its commit from the pin file (no git data needed). `CC`, `CPPFLAGS`, `CFLAGS` and `LDFLAGS` are honoured by
the plugin and the cores (distribution hardening). `make bundle` writes `SOURCES.txt` (the trees of the cores built, from the
pin file) into the bundle; a `SOURCES.txt` in the top folder is copied instead. Without `FM1_NO_FETCH`, the build scripts
fetch each pinned commit (`tools/fetch_sources.sh`) unless the tree is already at it.

Packages for others leave out the gated firmwares (see "Gated firmwares"): set `FM1_GATED=0` (without it they are
built). A recipe that links every pin line's tree should skip the lines of the cores `sh build.sh --gated` names.
Besides the tools above, the build needs `patch` (for `patches/`) and `numpy` for Python (SLOOP's generator, only with
the gated firmwares).

## Build your own package

For a personal build on your own machine, one script builds a package from this checkout (uncommitted changes
included) and can install it:

- **Arch Linux** (makepkg): `sh package/build-arch.sh`. It installs the build tools it needs with `sudo pacman`
  (git, cmake, patch, python-pillow, python-fonttools, python-numpy, lv2; `--nodeps` uses what is on PATH). The
  package is written to `build/pkg-arch/`; `--install` installs it with `sudo pacman -U`. zynthian-jalv and
  uniwidgets are optional dependencies: the plugin runs in any LV2 host, and the widget needs them.
- **Nura / postmarketOS** (abuild, on the device itself): `sh package/build-apk.sh`. It installs abuild and git with
  `doas` / `sudo apk` if needed, adds you to the `abuild` group (log in again after that), makes a signing key once
  (`abuild-keygen`), and lets `abuild -r` install the build tools. The package goes to `~/packages/apk/<arch>/`;
  `--install` installs it. It needs Nura's py3-pillow (with raqm) from the Nura repository.

Both build all the firmwares, **including the gated ones** (see "Gated firmwares"): such a package is for your own
use, not for passing on. `--no-gated` leaves those out.
`--check` also runs the tests (some minutes more). The firmwares are downloaded at their pinned commits, a few
hundred MB. If this checkout's `fm1vst-src/` already holds FM1VST at its pin (after a `sh build.sh`), it is copied
instead. The distribution recipes (arch-builds, nura-builds) build from the pinned source archives instead, without
network access.

## Playing it

The firmware and its patch are a **bank** and a **preset** (one bank per firmware; LV2 state, so snapshots keep them).
Changing the firmware saves the old core's flash and powers the new one on (a second or two of silence).

The controls on Zynthian's pages: Level, Notes as keys, Select, Algorithm, Knob 1..4, the 14 buttons (Btn FX .. OCT+), Clock and Latency (below).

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

**Timing**: notes, knobs and buttons reach the firmware a fixed 26.3 ms after the frame they came at (ZEN-1: 42.6 ms;
Latency Low: 7.8 ms; Safe at a host period of 256 frames, more at a larger one: see Latency), to 1 ms (the device clock's tick), on top of the host's period.

**Felucca with its parameters** (`FM1Player Felucca`, `urn:fm1player:felucca`): Felucca alone, its banks and presets as
in FM1Player, and its parameters as controls on Zynthian's pages: Part (which of the four parts the others show), Level,
Pan, Mute, the sends, the envelope, the engine's eight parameters (Engine 1..8: their meaning is the selected part's
engine's), LFO, voice, arpeggiator, scale and chord, pattern, the modulation matrix's first two slots and the song's
tempo, swing, tune, delay, reverb and chorus. They follow the firmware: turning a knob on the panel, loading a patch or
selecting another part moves them (on a zynthian with value followers: zynthian-ui branch fm1-params). MIDI learn
works on any of them, and a snapshot keeps their values. The widget's PARAMS button shows them as pages, with the
firmware's own names for the engine's parameters and its own value texts.

### Clock

The `clock` port (Clock: Off / Transport / MIDI in, default Transport; a selector on Zynthian's pages) chooses the MIDI clock
the firmware gets through its USB-MIDI input:

- **Transport**: made from the host's transport (`time:Position`; the `midi_in` port declares `atom:supports
  time:Position`, and jalv sends it on every change of play state, position or tempo). 24 pulses a quarter note, each at
  its frame (1 ms accurate). The pulses run on at the tempo while the transport stands. Start at the beginning: Start (FA)
  and the first pulse. Start elsewhere: Song Position (F2) and Continue (FB) with the pulse of the next sixteenth. A jump
  while playing: Stop (FC) first, then the same. Stop: FC. A firmware that powers on while the transport plays is told
  where it is. Clock messages on the MIDI input are dropped.
- **MIDI in**: the input's F8, FA, FB, FC and F2 go to the firmware (at their frames).
- **Off**: no clock at all (and the input's are dropped, as before).

Like the other ports it is saved in snapshots and user presets; the firmware banks and presets (LV2 state) do not change it.

What each firmware does with it (from its sources at the pinned commits; Felucca and FMini also checked by running them
with the clock, see `test/core_clock.c`):

| firmware | follows | setting |
|---|---|---|
| Felucca | tempo (overwrites its GLO tempo), sequencer / song, arp while playing, synced delay; FA restart, FB continue, FC pause; auto-stop after 500 ms without pulses | CLK = USB: **set by the plugin** (editor SysEx, in RAM as the GLO page; kept by its autosave). Clock Off sets INT. |
| FMini | as Felucca (same clock code) | **by hand once**: GLO > MIDI SETTINGS > MIDI CLOCK = USB (kept). Since FMini 2.6.0 this setting overrides CLK, so the plugin's SysEx no longer reaches it |
| GHOULBOX, Mini-Tone | as Felucca (its clock code) | **by hand**: HOME, HOME again (MIXER), CLOCK page: CLK = USB (part of the project; kept by its autosave) |
| JIANT FM | as Felucca | **by hand**: GLO > GLOBAL > CLOCK = USB (part of the project; kept by its autosave) |
| Skiff | as Felucca, tempo averaged over 8 beats; also **Song Position** (F2: jumps there while playing) | **by hand once**: MENU > MIDI > CLOCK = USB (a unit setting, kept) |
| Echofield | tempo; the PULSE steps lock to the beat grid each quarter, the delay snaps to note values (follows the pulses also while stopped); FA / FB play, FC stop | none: always follows |
| Mutable Dreams | sequencer steps (one per 6 pulses, only while playing), FA rewind, FB continue, FC stop; stops after 2 s without pulses | **by hand after every power-on**: GLO > MIDI > CLOCK = USB (it boots INTERNAL). While not INTERNAL it refuses SAVE, user bank saves and backups. |
| CoralFlower | beat grid, arp, synced delay, pattern sequencer and drum machine (pulse-locked); FA / FB restart the beat; FC and FA do not stop / start the sequencer; the beat falls one pulse early (firmware) | **by hand once**: GLO > MIDI > CLOCK = In (persistent, default Off) |
| ChoralRoot | tempo (averaged, no phase lock) for the arp, patterns and delay; the looper locks to the pulses; FA / FB / FC drive the looper (FA also restarts arp and pattern) | **by hand once**: Options > MIDI Clock = In (persistent, default Out) |
| Frodhes | tempo (arp grid, synced effects, the pattern recorder); FA / FB start the recorder, FC stops it | MIDI page > CLOCK = EXT (the default) |
| Mighty Arp | each pulse is an arp step; FA from the top, FB on, FC hold; without pulses the arp waits | **by hand**: GLOBAL > CLOCK = EXT (kept after SAVE) |
| DUB-1, AMB-1 | the generative piece's steps and tempo (one step every 6 pulses while playing); FA from the top, FB on, FC stop; half a second without pulses: its own tempo again | none: always follows |
| FoMni-1 | rhythm steps and tempo; FA / FB / FC; 0.6 s without pulses: its own tempo | none: always follows |
| X0X | sequencer tempo (measured from the pulses) and steps; FA / FB / FC; 0.5 s without pulses: its own tempo, playing on | none: always follows (the screen says FOLLOWING MIDI CLOCK) |
| LOOM-8 | sequencer tempo and steps; FA / FB / FC; 0.5 s without pulses: its own tempo | GLO > Setup > CLOCK = receive (the default; a unit setting, kept across projects) |
| Melodee | as Felucca (its clock code), and **Song Position**; it takes the transport only after FA / FB / FC, and stops after 500 ms without pulses | **by hand once**: GLO > GLOBAL > CLK = USB (default INT; a unit setting) |
| SLOOP | tempo (averaged over 8 beats, 40-240 BPM), sequencer; FA from the top, FB on, FC stop; F2 dropped | **by hand once**: GLO > SYSTEM > SYNC = USB (default INT; a unit setting) |
| OberVave, GR!MM | nothing in the plugin: the firmwares follow clock on the unit (OberVave SYNC AUTO, GR!MM 3.0 SYSTEM 2 > CLOCK), but FM1VST's native glue does not hand them the pulses (an FM1VST glue matter) | - |
| Vector37 | nothing (realtime messages ignored) | - |
| ZEN-1 | nothing (no tempo) | - |

Only Skiff and Melodee handle Song Position: after a jump in the song the others continue from their own position; a start from the
beginning lines them up again. The plugin sets no setting where it could only be reached by navigating the panel (Mutable
Dreams, FMini and the Felucca forks) or not at all through MIDI (CoralFlower, ChoralRoot).

### MIDI channels

MIDI reaches the firmware with its channels unchanged, as from a computer over USB (with Notes as keys on, notes press
the panel's keys whatever their channel). Which channel plays which track (from the sources at the pinned commits):

| firmware | tracks / parts | channel -> track (default) | setting on the unit |
|---|---|---|---|
| ChoralRoot | 2: Chord, Bass | 1 Chord, 2 Bass (notes play the sound, no chords built); others ignored | Options > MIDI Perform, MIDI Bass (Off, 1-16); MIDI Keys (notes press the unit's keys), MIDI Roots (chord roots), both Off by default; kept |
| CoralFlower | 1 (keys); 2 in Direct | every channel presses the unit's keys (folded into F3..G5) | GLO > MIDI > NOTES IN = FM-1 keys / Roots / Direct, IN CH = All / 1-16; Direct: GLO > Channels > CHORD CH (1), BASS CH (2); kept |
| Felucca | 4 | 1-4 -> T1-T4, 5-16 ignored | MENU (hold HOME) > MIDI > MIDI IN = CH1-4 / SEL / CH5-8 / CH9-12 / CH13-16 / TRACK (T1-T4 CHANNEL: 1-16, OMNI, OFF); saved with the project |
| FMini | 1 | every channel | GLO > GLOBAL > MIDI SETTINGS > MIDI CHANNEL = ALL / 1-16; MIDI IN must stay USB or ALL; kept |
| GR!MM | 4 (6 voices) | 1-4 -> T1-T4, 5-16 ignored; only notes and CCs | hold HOME > SYSTEM > MIDI CHANNEL = 1-4 .. 13-16, ALL > SEL, CH n > SEL; kept |
| Frodhes | 1 | every channel | GLO (3 times) > MIDI > CHANNEL = ALL / 1-16; kept |
| GHOULBOX | 4 | 1-4 -> T1-T4, 5-16 ignored | MENU (hold HOME) > MIDI > MIDI IN = CH1-4 / SEL / CH5-8 / CH9-12 / CH13-16; saved with the project |
| JIANT FM | 6 | 1-6 -> T1-T6, 7-16 ignored; but program change on 16 picks the song section (0-3) / project (16-23) | GLO > SYSTEM > ROUTE = CH1-6 / SEL; saved with the project |
| Mini-Tone | 6 | 1-6 -> T1-T6, 7-16 ignored | MENU (hold HOME) > MIDI > MIDI IN = CH1-6 / SEL / CH5-10 / CH9-14 / CH13-16 (T1-T4 only); saved with the project |
| OberVave | 4: A-D | every channel plays the selected track (OMNI) | GLO > GLOBAL > MIDI CH = OMNI / n: n plays the selected track (its program change track A), n+1..n+3 tracks B-D; kept |
| Skiff | 6 | 1-6 -> T1-T6, 7-16 ignored | MENU (hold HOME) > MIDI: MIDI IN = CH1-6 / SEL, T1-T6 CHANNEL (OFF, 1-16, EXT), AUTO CHANNEL (plays the selected track), REMOTE (CCs press buttons, turn knobs); kept |
| Echofield | 1 | every channel | GLO > SYSTEM > MIDI CH = OMNI / 1-16; kept |
| Mighty Arp | 1 | every channel | GLO (GLOBAL) > MIDI CH = ALL / 1-16; kept after SAVE |
| Mutable Dreams | 6 (4 with the Lo-Fi kit, on T4's channel) | 1-6 -> T1-T6, 7-16 ignored; CC 16-19 / 48-51 on 16 drive the macros | GLO > MIDI: SELECT picks the track, K3 MIDI IN = OFF / CH 1-16 (tracks on one channel play together), K4 CH16 MACROS; kept after Stop + SAVE |
| Vector37, ZEN-1 | 1 | every channel | none (Vector37's MIDI IN setting is SMK-37 only) |
| DUB-1 | 1 (generative) | 1: a note switches that note of the scale on or off, CCs turn the knobs (a fixed map); others ignored | none |
| AMB-1 | 1 (generative) | 1: a note switches that note of the scale on or off; others ignored | none |
| FoMni-1 | 1 | 1 strums the nearest string, 2 the chord (held keys), 3 the unit's keys | none |
| Melodee | 4 synth tracks (+ 4 MIDI-only tracks) | 1-4 -> T1-T4; 10 -> the track with the DRUM (909) engine | GLO > SYSTEM > ROUT = CH1-4 / SEL / CH5-8 / CH9-12 / CH13-16, DRUM (10), MIDI (USB / TRS); kept (ROUT also loaded with a project) |
| SLOOP | 3 synth tracks + drums | 1-3 -> T1-T3, 10 -> drums (T4), others play the selected track; program change (with bank select) sets a track's sound | GLO > MIDI: CH1-CH3, CH4, OTHER = SEL / OFF; GLO > SYSTEM > IN = NOTES / CLOCK / CH n; GLO > MIDI 3: FX CH, REMOTE; unit settings |
| X0X | 5 parts | 2 303A, 3 303B (overlapping notes slide, velocity >= 100 accents), 4 break slices (notes 36-43), 10 the 909, 11 the 808 (GM drum notes); 1 the mixer's CCs | GLO > MIDI > 909 / 808 / 303A / 303B / BREAK MIDI CH (OFF, 1-16), MIX MIDI CH; kept |
| LOOM-8 | 8 tracks | 1-8 -> T1-T8 (notes, CCs, bend); 9 / 10 FX I / II (CCs); 11 the master and scenes (notes 36-67 or program change 0-31 pick scenes 1-32); 12-16 the selected track | none (fixed) |

SEL (and OberVave's OMNI) plays the selected track from every channel. DRUM tracks (Felucca, GHOULBOX, JIANT FM,
Mini-Tone, Skiff) take the GM drum notes on their channel (36 kick, 38 snare, 39 clap, 42 / 46 hats; notes outside
35..81 fold into 36..47, JIANT FM plays variations there); Mutable Dreams' Lo-Fi kit has its 8 pads on 36, 38, 42, 45,
37, 46, 39, 51.

On Zynthian (the help page has the same as recipes):

- **One track from a chain**: the chain's MIDI Controllers page, **Engine channel** = the track's channel (zynthian-ui
  with the Engine channel controller, `docs/engine-midi-channel.md` there). Each FM1Player chain is a unit of its own.
- **All tracks from one chain**: the chain on ALL MIDI channels; a keyboard, external sequencer or zynseq on the track
  channels plays the tracks.
- **Pad patterns per track**: an ALL chain has no pad column; add an empty MIDI chain per track channel, its MIDI output
  routed nowhere (else the notes double), and put the patterns in their columns. Each uses one of the 16 MIDI chains.

### Latency

The `latency` port (Latency: Safe / Low, default Safe; a selector on Zynthian's pages, kept in snapshots) chooses who runs
the firmware:

- **Safe**: a worker thread runs it about 17 ms ahead of the audio (ZEN-1: 35 ms), in a ring that absorbs the firmware's
  bursts (a screen redraw can take several ms of one device ms). What you play reaches the firmware a fixed 26.3 ms later
  (ZEN-1: 42.6 ms). These are at a host period of 256 frames at 48 kHz (the Duet's, where the ring was measured); a
  larger period adds its excess to the ring and the latency, as the ring must cover one period more: at 1024 frames
  (48 kHz) 33.4 ms ahead, 42.3 ms (ZEN-1 50.8 / 59.7 ms); at 2048 54.7 / 63.6 ms. The period comes from the host's
  buf-size options and the largest period `run()` sees (it grows at once; it shrinks at the next firmware power-on).
  The worker asks the scheduler for a fast CPU (uclamp: a big core at a high clock; else nice -10;
  `FM1_WORKER_SCHED=fifo` makes it SCHED_FIFO just below the audio thread).
- **Low**: the audio thread runs it, each period the device milliseconds that fall due (as FM1VST's own engine does).
  What you play reaches the firmware 7.8 ms later, still at its exact place in the period, so the Clock keeps its timing.
  A period whose firmware work does not fit is an xrun: no fallback, you hear it. The screen, the flash saves and the
  loading of a firmware stay on the worker thread. Switching is safe at any time (a short jump in the sound).

Measured on a Chromebook Duet (MT8183, 256 frames at 48 kHz, zynthian with 12 chains running), 2.5 min of playing, preset
changes, knob turns and the sequencer per firmware: in Low, ChoralRoot, CoralFlower, Felucca, FMini, GR!MM, Echofield,
Mutable Dreams and Vector37 had no late period (GR!MM and Mutable Dreams use up to ~85 % of a period, so with busier
chains they may not fit; Mutable Dreams is borderline); ZEN-1 had 13 (its preset and scene changes redraw for up to
10 ms): Low is not suitable for it, keep it on Safe (it stays selectable). The newer firmwares are not measured yet.
Melodee, SLOOP, X0X and LOOM-8 run the unit's second CPU core on the same thread, so they are likely the heaviest.

## Limits

- One instance per process (cores keep their state in C globals). Zynthian runs each chain's plugin in its own process, so
  several chains work, each with its own firmware.
- Zynthian's controllers are the fixed ports above; FM1VST's per-firmware parameter maps (named, absolute values) are not exposed.
- A firmware may legitimately show an empty screen (ChoralRoot's chord view with nothing held is black).
- Latency Safe: the audio ring keeps about 17 ms ahead (ZEN-1 35 ms); events reach the firmware a fixed 26.3 ms late
  (ZEN-1 42.6 ms; Low: 7.8 ms, see Latency), at a host period of 256 frames; a larger period adds its excess. Not reported as plugin latency.
- The firmware's MIDI output (what the unit sends to a computer) is not forwarded.
- Every core is built from FM1VST's recipes and glue, as FM1VST's own plugin runs them (Vector37's author calls its FM-1
  mode experimental). Mutable Dreams' Bluetooth is not available, nor are its or LOOM-8's extra output channels
  (one stereo pair: the master).
- OberVave and GR!MM 3.0 follow MIDI clock on the unit but not here: FM1VST's native glue does not pass them the pulses.
