#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Ronald Summers and contributors
# Writes fm1player.ttl for the cores found in a directory (*.fm1core, sorted: the plugin lists them in the same
# order, and the Firmware port's value is the index).   gen_ttl.py OUT.ttl CORES_DIR [FM1PLAYER_SO]
# With the plugin's .so (make bundle passes it): the URIs of single firmwares with their parameters as ports
# (fm1params.h; PARAM_URIS below), written to fm1player_<id>.ttl next to OUT.ttl from the .so's own slot list.
import ctypes, os, re, sys
version = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "VERSION")).read().strip()
major, minor, micro = (int(n) for n in version.split("."))
out_path, cdir = sys.argv[1], (sys.argv[2] if len(sys.argv) > 2 else "cores")
so_path = sys.argv[3] if len(sys.argv) > 3 else None
ids = sorted(f[:-len(".fm1core")] for f in os.listdir(cdir) if f.endswith(".fm1core")) if os.path.isdir(cdir) else []
if not ids:
    ids = ["none"]
HEAD = """@prefix lv2:   <http://lv2plug.in/ns/lv2core#> .
@prefix atom:  <http://lv2plug.in/ns/ext/atom#> .
@prefix midi:  <http://lv2plug.in/ns/ext/midi#> .
@prefix time:  <http://lv2plug.in/ns/ext/time#> .
@prefix doap:  <http://usefulinc.com/ns/doap#> .
@prefix rdfs:  <http://www.w3.org/2000/01/rdf-schema#> .
@prefix rdf:   <http://www.w3.org/1999/02/22-rdf-syntax-ns#> .\n@prefix state: <http://lv2plug.in/ns/ext/state#> .\n@prefix pprops: <http://lv2plug.in/ns/ext/port-props#> .\n@prefix urid:  <http://lv2plug.in/ns/ext/urid#> .
@prefix pg:    <http://lv2plug.in/ns/ext/port-groups#> .
@prefix opts:  <http://lv2plug.in/ns/ext/options#> .
@prefix bufsz: <http://lv2plug.in/ns/ext/buf-size#> .
%s
<%s>
    a lv2:Plugin , lv2:InstrumentPlugin ;
    doap:name "%s" ;
    lv2:minorVersion %d ;
    lv2:microVersion %d ;
    doap:license <https://www.gnu.org/licenses/gpl-3.0.html> ;
    rdfs:comment "%s" ;
    lv2:requiredFeature urid:map ;
    lv2:extensionData state:interface ;
    lv2:optionalFeature lv2:hardRTCapable , opts:options ;
    opts:supportedOption bufsz:nominalBlockLength , bufsz:maxBlockLength ;
    lv2:port [
        a lv2:InputPort , atom:AtomPort ;
        atom:bufferType atom:Sequence ;
        atom:supports midi:MidiEvent , time:Position ;
        lv2:index 0 ; lv2:symbol "midi_in" ; lv2:name "MIDI in" ;
    ] , [
        a lv2:OutputPort , lv2:AudioPort ;
        lv2:index 1 ; lv2:symbol "out_l" ; lv2:name "Out L" ;
    ] , [
        a lv2:OutputPort , lv2:AudioPort ;
        lv2:index 2 ; lv2:symbol "out_r" ; lv2:name "Out R" ;
    ]"""
ports = []   # (symbol, name, default, min, max, extra)
ports.append(("level", "Level", "0.7", "0", "1", ""))
ports.append(("notes", "Notes as keys", "0", "0", "1", "lv2:portProperty lv2:integer , lv2:toggled ;"))
for s, n in [("select", "Select"), ("algorithm", "Algorithm"), ("k1", "Knob 1"), ("k2", "Knob 2"), ("k3", "Knob 3"), ("k4", "Knob 4")]:
    ports.append((s, n, "64", "0", "127", "lv2:portProperty lv2:integer ;"))
BUTTONS = ["FX", "SEL", "ENV", "LFO", "EDIT", "GLO", "HOME", "SAVE", "ARP", "SEQ", "PLAY", "REC", "OCT-", "OCT+"]
def bsym(s):
    return s.lower().replace("-", "_dn").replace("+", "_up")
for s in BUTTONS:
    ports.append(("btn_" + bsym(s), "Btn " + s, "0", "0", "1", "lv2:portProperty lv2:integer , lv2:toggled ;"))
# The device panel's ports (fm1player_lv2.c C_PRESETS ..): for a panel widget or a controller mapping, kept off zynthian's
# control pages (pprops:notOnGUI). The PRESETS knob is relative as the others; the hold ports hold a button while 1; a key
# port holds its key with its value as the velocity (0 up). No scale points: a port with two or more becomes a selector.
OFF = "pprops:notOnGUI"
ports.append(("presets", "Presets", "64", "0", "127", "lv2:portProperty lv2:integer , %s ;" % OFF))
for s in BUTTONS:
    ports.append(("hold_" + bsym(s), "Hold " + s, "0", "0", "1", "lv2:portProperty lv2:integer , lv2:toggled , %s ;" % OFF))
NOTE = ["C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"]
for k in range(27):
    n = 53 + k
    ports.append(("key_%02d" % k, "Key %s%d" % (NOTE[n % 12], n // 12 - 1), "0", "0", "127", "lv2:portProperty lv2:integer , %s ;" % OFF))
# Clock (fm1player_lv2.c C_CLOCK): the MIDI clock the firmware gets. Three scale points: zynthian shows it as a selector.
#   Off: none; Transport (default): 24-ppqn clock, Start / Stop / Continue / Song Position made from the host's
#   time:Position; MIDI in: the clock messages of the MIDI input, passed on (in the other two they are dropped)
ports.append(("clock", "Clock", "1", "0", "2", "lv2:portProperty lv2:integer , lv2:enumeration ;\n"
              "        lv2:scalePoint [ rdfs:label \"Off\" ; rdf:value 0 ] , [ rdfs:label \"Transport\" ; rdf:value 1 ] ,\n"
              "            [ rdfs:label \"MIDI in\" ; rdf:value 2 ] ;"))
# Latency (fm1player_lv2.c C_LATENCY): who runs the firmware. Safe (default): a worker thread, 17 ms ahead in a ring (ZEN-1
#   35 ms), events reach the firmware 26.3 ms after they were played (ZEN-1 42.6 ms; at a period of 256, a larger period
#   adds its excess); Low: the audio thread itself, the device ms each period takes, events
#   7.8 ms after (a firmware whose worst period does not fit the audio cycle is heard as xruns: see the README's table)
ports.append(("latency", "Latency", "0", "0", "1", "lv2:portProperty lv2:integer , lv2:enumeration ;\n"
              "        lv2:scalePoint [ rdfs:label \"Safe\" ; rdf:value 0 ] , [ rdfs:label \"Low\" ; rdf:value 1 ] ;"))
GENERIC = "Plays FM-1 firmware cores (FM1VST *.fm1core modules) as an LV2 instrument: pick the firmware and patch with the banks and presets (LV2 state); the knobs and buttons are ports."


def port_ttl(i, s, n, d, lo, hi, extra, out=False):
    return " , [\n        a lv2:%s , lv2:ControlPort ;\n        lv2:index %d ; lv2:symbol \"%s\" ; lv2:name \"%s\" ;\n        lv2:default %s ; lv2:minimum %s ; lv2:maximum %s ;\n%s    ]" % (
        "OutputPort" if out else "InputPort", i, s, n, d, lo, hi, ("        " + extra + "\n") if extra else "")


def plugin_ttl(uri, name, comment, groups="", params=()):
    out = HEAD % (groups, uri, name, minor, micro, comment)
    for i, (s, n, d, lo, hi, extra) in enumerate(ports):
        out += port_ttl(3 + i, s, n, d, lo, hi, extra)
    for p in params:
        out += port_ttl(*p)
    return out + " .\n"


open(out_path, "w").write(plugin_ttl("urn:fm1player:lv2", "FM1Player", GENERIC))
print(len(ports) + 3, "ports,", len(ids), "firmware(s):", ", ".join(ids))

# ---- the URIs of single firmwares with their parameters as ports (fm1params.h) ---------------------------------------
# One URI per firmware whose core has a Tier 2 parameter map: the generic plugin's ports, then per slot (the .so's
# fm1player_params_describe(), so the TTL is the plugin's own list): <sym> (input), <sym>_val (output: the firmware's
# value, zynthian's controller follows it), for a META slot (an engine's parameter) also <sym>_min / <sym>_max.
# GROUPS (pg:group, one controller page or widget section each): the device page the map's path names ("... (ENV)"),
# without " DEST" / " 2" (ENV and ENV DEST are one group), else the path's first word (mixer: the part's level, pan,
# mute, with the Part selector; edit: the engine's parameters); GROUP_NAMES names them. Groups in order of their first
# slot, before the panel's ports (lv2:displayPriority).
PARAM_URIS = {"felucca": "urn:fm1player:felucca"}
GROUP_NAMES = {"FX": "Sends", "ENV": "Envelope", "LFO": "LFO", "VOICE": "Voice", "ARP": "Arpeggiator",
               "SCL": "Scale", "CHORD": "Chord", "GLOBAL": "Global", "DLY": "Delay", "REVERB": "Reverb",
               "CHORUS": "Chorus", "PATTERN": "Pattern", "MOD": "Modulation", "mixer": "Part", "track_select": "Part",
               "edit": "Engine"}
META_NAME = "Engine %d"                                   # a META slot's port name (its real one changes: the widget's)


def describe(so, core):
    lib = ctypes.CDLL(os.path.abspath(so))
    lib.fm1player_params_describe.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_uint32]
    buf = ctypes.create_string_buffer(1 << 18)
    n = lib.fm1player_params_describe(os.path.abspath(core).encode(), buf, len(buf))
    if n < 0:
        return []
    slots = []
    for line in buf.value.decode("utf-8", "replace").splitlines():
        f = line.split("\t")
        slots.append(dict(port=int(f[0]), sym=f[1], meta=f[2] == "1", name=f[3], min=int(f[4]), max=int(f[5]),
                          default=int(f[6]), flags=int(f[7]), unit=f[8], path=f[9], names=f[10].split("|") if f[10] else []))
    return slots


def group_of(path):
    m = re.search(r"\(([A-Z][A-Z0-9 ]*)\)", path)
    key = m.group(1) if m else re.split(r"[ :]", path, maxsplit=1)[0]
    key = re.sub(r" (DEST|\d+)$", "", key)
    return GROUP_NAMES.get(key, key.title() if key else "Parameters")


def ttl_str(t):
    return t.replace("\\", "\\\\").replace('"', '\\"')


def param_ports(uri, slots):
    gorder = []
    for sl in slots:
        g = group_of(sl["path"])
        if g not in gorder:
            gorder.append(g)
    gsym = {g: "g_" + re.sub(r"[^a-z0-9]+", "_", g.lower()).strip("_") for g in gorder}
    groups = "".join('\n<%s#%s> a pg:Group ; lv2:symbol "%s" ; lv2:name "%s" ; lv2:displayPriority %d .\n'
                     % (uri, gsym[g], gsym[g], ttl_str(g), len(gorder) - i) for i, g in enumerate(gorder))
    out, k, expect = [], 0, 3 + len(ports)
    for sl in slots:
        assert sl["port"] == expect, "the .so's port layout differs from gen_ttl.py's (%d, %d)" % (sl["port"], expect)
        grp = "pg:group <%s#%s> ;" % (uri, gsym[group_of(sl["path"])])
        if sl["meta"]:
            k += 1
            name, lo, hi, d, pts = META_NAME % k, -64, 127, 0, ""
        else:
            name, lo, hi, d = sl["name"], sl["min"], sl["max"], sl["default"]
            pts = ""
            if sl["names"] and len(sl["names"]) == hi - lo + 1:
                pts = " , lv2:enumeration ;\n        lv2:scalePoint " + " ,\n            ".join(
                    '[ rdfs:label "%s" ; rdf:value %d ]' % (ttl_str(t or "-"), lo + i) for i, t in enumerate(sl["names"]))
        out.append((expect, sl["sym"], ttl_str(name), d, lo, hi, "lv2:portProperty lv2:integer%s ;\n        %s" % (pts, grp)))
        out.append((expect + 1, sl["sym"] + "_val", ttl_str(name) + " (value)", d, lo, hi, "lv2:portProperty lv2:integer ;", True))
        expect += 2
        if sl["meta"]:
            out.append((expect, sl["sym"] + "_min", ttl_str(name) + " (min)", 0, -32768, 32767, "lv2:portProperty lv2:integer ;", True))
            out.append((expect + 1, sl["sym"] + "_max", ttl_str(name) + " (max)", 0, -32768, 32767, "lv2:portProperty lv2:integer ;", True))
            expect += 2
    return groups, out


param_uris = {}                                           # firmware id -> URI written
if so_path and ids != ["none"]:
    for fid, uri in PARAM_URIS.items():
        if fid not in ids:
            continue
        slots = describe(so_path, os.path.join(cdir, fid + ".fm1core"))
        if not slots:
            print("%s: no parameter map in its core: no %s" % (fid, uri))
            continue
        groups, pp = param_ports(uri, slots)
        name = NAMES.get(fid, fid) if "NAMES" in globals() else fid
        param_uris[fid] = (uri, slots, groups)
        print("%s: %d parameters (%d ports)" % (uri, len(slots), len(pp)))

# ---- banks and presets: one bank per firmware, one preset per patch -------------------------------------------------
# A preset is the firmware's id (and its index, for older plugins) plus the patch (LV2 state; no ports) (the number of
# steps from power-on, see fm1player_lv2.c).
# NAMES: the label of the bank. COUNT: how many patch presets to list. 200 (FMini 2.6.0) and 71 (Felucca) are the lengths of the
# patch lists, measured by stepping until the screen repeats; the other firmwares are not measured yet, so they list a
# short run of steps ("Step NN") that recall exactly but do not stand for known patch numbers. Raise a count once known.
NAMES = {"choralroot": "ChoralRoot", "coralflower": "CoralFlower", "echofield": "Echofield", "felucca": "Felucca",
         "fmini": "FMini", "grimm": "GR!MM", "mutabledreams": "Mutable Dreams", "vector37": "Vector37", "zen1": "ZEN-1"}
NAMES.update({"frodhes": "Frodhes", "ghoulbox": "GHOULBOX", "jiant": "JIANT FM", "mightyarp": "Mighty Arp",
              "minitone": "Mini-Tone", "obervave": "OberVave", "skiff": "Skiff"})     # (patch lists not measured yet)
NAMES.update({"dub": "DUB-1", "fomni": "FoMni-1", "amb": "AMB-1", "melodee": "Melodee", "sloop": "SLOOP", "x0x": "X0X",
              "loom": "LOOM-8"})
# PATCHES: the firmware's own patch names, read off its screen, in order; the Presets value of the Nth is N-1.
PATCHES = {"coralflower": """FM INIT|FM BRASS|FM PAD|FM MARIMBA|FM ORGAN|FM PLUCK|FM DX TINE|FM BRASS SECT|FM BELLS|FM CLAVINET|FM STRINGS|FM SYNC LEAD|FM HARP|FM STEEL DRUM|FM PIANO|FM HALO PAD|FM SPARKLE PAD|FM VOX PAD|FM BLOOM PAD|FM WAVE PAD|FM ICE PAD|VA INIT|VA LUSH PAD|VA WARM PAD|VA GLASS PAD|VA SLOW STRINGS|VA ENSEMBLE STR|VA SYNTH BRASS|VA SOFT BRASS|VA POLY KEYS|VA PWM KEYS|VA CLAV|VA SOFT LEAD|VA HOLLOW|VA BELLS|VA SWEEP PAD|VA SOFT AAH|VA ORGANISH|VA MORPH PAD|VA VINYL KEYS|VA WIDE STRINGS|VA CLOUD PAD|VA SHIMMER|VA BREATH PAD|VA TAPE STRINGS|VA AURORA|VA GLOW PLUCK|VA DREAM BELLS|VA HAZE|VA STAR KEYS|VA PWM PAD""".split("|")}
PATCHES["fmini"] = "MINI LEAD|MOOG BASS|PLUCK ARP|PAD SWELL|SINE SOLO|SPACE DRONE|CS-80 BRASS|LUSH STRINGS|AURA ATMOS|UFO|EMERSON|NUMAN|HAMMER|FIFTHS|RAVE ARP|ACID LEAD|PULSE HERO|TITAN|FUZZ LEAD|GROWL|MOOG FLUTE|G-FUNK|MEGA LEAD|BANKS|OBOE|SOLO VIOLIN|DREAMER|WHISTLE|MELLOW PULSE|SAX LEAD|MINI BASS|CHAMELEON|SUB BASS|WOBBLE BASS|OCTAVE PUMP|SEQ BASS|REESE|RUBBER|FUZZ BASS|WONDER BASS|SOLINA|WARM PAD|JUNO PWM|CHOIR|SWEEP PAD|ANGELS|ECLIPSE|PULSE PAD|CELLOS|AIR PAD|MOOG BRASS|JUMP BRASS|TRUMPET|FRENCH HORN|BRASS STAB|BRASS SWELL|HORN RIFF|TROMBONE|FLUGEL|FANFARE|PLUCK SAW|MARIMBA|KALIMBA|FUNK ARP|NYLON|STEELDRUM|8-BIT ARP|PIZZICATO|POP PLUCK|HARP|CLAVINET|PIPE ORGAN|SYNTH PIANO|HARPSICHORD|VIBES|WURLY|TUBULAR|MUSIC BOX|ACCORDION|FARFISA|DARK DRONE|STAR DUST|ALIEN CHOIR|GLASS HARP|NORTHERN SKY|PULSAR|IRON DRONE|GHOST SEQ|HORROR|SINGING BOWL|JET SWEEP|THUNDER|WIND|SIREN|TELEPHONE|POWER UP|LASER ZAP|HELICOPTER|ROBOT|CALM SEA|SUNRISE|NIGHT SWIM|GLASS ARP|I FEEL ARP|VELVET EP|TIN WHISTLE|BRASS RISE|STACCATO|MONO SYNC|SOUL KEYS|OVERDRIVE|MACHINE|SAW WALL|STRIKE|BIG HOOK|ANGRY BUZZ|CRUNCH|CONTROL|SIREN LEAD|MOSQUITO|MELLOW MAN|FLUTE SOFT|HONEY LEAD|MOONLIGHT|SOFT CLAR|VOICE OOH|WARM SQR|SILK PAD LD|BELL LEAD|DREAM FLUTE|SUB SINE|ROUND 808|RUBBER SUB|OCTAVE PLK|WOBBLE|STEP BASS|REED BASS|TUBE BASS|DOUBLE SAW|PLUCK BASS|VELVET PAD|AURORA|MIST STR|SWELL PAD|OBOE PAD|CHOIR SOFT|HEAVEN|GLOW PAD|MIDNIGHT ST|BREATHE|BIG BRASS|MUTE TRP|SAX BRASS|STAB 2|HORN SECT|SYNTH HORN|POWER BRS|MUTED HRN|OCT BRASS|BRASS DRONE|HARP 2|KOTO|MARIMBA 2|CLAV FUNK|STEEL PLUCK|ACOUSTIC|TICK PLK|BANJO|PLUCK ARP 2|CHIME BOX|CLAV SOFT|WURLI 2|HARPSI 2|DRAWBAR|E.PIANO|ELEC PIANO|MELLOTRON|MALLET KEY|CHORUS EP|HAMMOND|DEEP SWELL 2|GHOST CHOIR|PULSE DRONE|OCEAN|STARFIELD|MOTHER|FOG BELLS|MACHINE HUM|VOID|TIDAL|RISER|IMPACT|RAYGUN|STATIC|CARPET|SPACESHIP|BEEP BOOP|GLITCH FX|TAPE STOP|SUB DROP".split("|")
PATCHES["felucca"] = "ANALOG ACID|ANALOG SINE KEY|ANALOG RAVE|ANALOG SUB BASS|ANALOG PLUCK|ANALOG BRASS|ANALOG WIND|ANALOG STRINGS|FM6 TINE EP|FM6 BELL|FM6 FM BASS|FM6 BRASS|FM6 PAD|FM6 MARIMBA|FM6 ORGAN|FM6 PLUCK|PHASE BRASS|PHASE ORGAN|PHASE STRING|PHASE RESO|PHASE BELL|PHASE WIRE|LOFI PULSE LD|LOFI WAVE BASS|LOFI ARP 8BIT|LOFI WAVE LEAD|LOFI STEP LEAD|SAMPLE PIANO|SAMPLE FLUTE|SAMPLE SAX|VOICE CHOIR AAH|VOICE VOX LEAD|VOICE WOW BASS|VOICE WHISPER|TRIO FAT BASS|TRIO ARP LEAD|TRIO SYNC LEAD|TRIO RING BELL|TRIO CHIP CHOIR|WHEEL FULL ORGAN|WHEEL JAZZ PERC|WHEEL GOSPEL|WHEEL SOFT FLUTE|WHEEL ROCK DRIVE|GRAIN CLOUD PAD|GRAIN GLITCH|GRAIN FROZEN|GRAIN SHIMMER|PHYS BELL TREE|PHYS MARIMBA|PHYS PLUCK|PHYS BOWED METAL|PHYS KALIMBA|PHYS HAND DRUM|PHYS TOMS|PHYS DRONE STRING|PHYS HARP|NOISE WIND|NOISE RAIN|NOISE ARCADE|NOISE METAL|SLICE CHOP|SLICE STUTTER|DRUM DRUM KIT|DRUM DEEP KIT|DRUM TIGHT KIT|DRUM PERC KIT|ANALOG SAW LEAD|ANALOG SOFT PAD|ANALOG SQR BASS|ANALOG PWM STR".split("|")      # (Felucca's screen shows no number: they are numbered from 01 in the order the knob steps)
PATCHES["choralroot"] = "INIT|TINE EP|FM BELL|FM BASS|BRASS|FM PAD|MARIMBA|FM ORGAN|FM PLUCK|DX TINE|BRASS SECT|SOLID BASS|BELLS|DX MARIMBA|CLAVINET|DRAWBARS|STRINGS|GLASS PAD|SYNC LEAD|HARP|KALIMBA|FLUTE|STEEL DRUM|SAW BASS|TUBULAR|PIANO".split("|")
# Echofield steps through 16 user slots (U01..U16: empty until saved on the firmware) and then 15 factory presets (F01..F15),
# then wraps. LABELS gives its labels in that order (the Presets value is the position); the bank sorts F before U.
LABELS = {"echofield": ["U%02d (user slot)" % (i + 1) for i in range(16)] + ["F%02d %s" % (i + 1, n) for i, n in enumerate("FELT CLOUDS|GLASS CHOIR|DUST LIGHTS|WARM TIDE|SLOW TAPES|DEEP WATER|RAIN CATHEDRAL|KALIMBA STEPS|HYMN|BREATH CHOIR|NIGHT CURRENT|GLASS RAIN|BROKEN STARS|FAR BROADCAST|INIT".split("|"))]}
PATCHES["grimm"] = "MONK DRONE|ABYSS|IRON LUNG|TOMB HUM|STATIC PRAYER|DEEP WELL|CRYPT PAD|ASH VEIL|FROZEN HALL|LAST LIGHT|MOSS|BLACK VELVET|IRON BELL|FUNERAL CHIME|RUST GONG|GLASS HARP|BOWED BELL|SHRINE|FUNERAL ORGAN|CHAPEL|DEAD HARPSICHORD|MUSIC BOX|CATHEDRAL KEYS|BONE PIANO|WRAITH|LANTERN|SPIDER PLUCK|LUTE|CANDLE|WIND THRU STONE|CHOIR OF GHOSTS|MONKS|WHISPER CHORUS|VIGIL|HOLLOW HYMN|GREGORIAN|PLAINCHANT|CATHEDRAL CHOIR|NUNS|HAUNTED STRINGS|DUNGEON BRASS|WAR HORN|CELLO GRAVE|SORROW STRINGS".split("|")      # (its power-on screen is outside the cycle of 44 (GR!MM 3.0): the first patch is one step on)
PATCHES["mutabledreams"] = "Velvet Mist|Soft Machines|Six Kicks|Resonant Field|Waxed Strings|Porcelain After Hours|Velour Nightfall|Ochre Circuit|Particle Estuary|Parlour Saw Evening|Parchment Circle|Six Brushes|Wool Lanterns|Stillwater Room|Pearl Fern|Dub Estuary|Static Meadow|Silk Estuary|Hearth Letters|Honey Bass Waltz|Slow Altitude|Velvet Circuit|Ferns At Dusk|Cedar String Table|Chapel of Fog|Odd Islands|Linen Evening|Open Door Session|Slow Monolith|Velvet Cello Cellar|Winter Rosin|Midnight Traction|Moonstone Vessel|Six Leaves|Pearl Lagoon|Nylon Postcards|Fracture Bloom|Gourd And Footsteps|Honey Lagoon|Basement Current|Low Horizon|Worn Cassette|Low Lantern Dub|Paper And Glass|Skin And Stone|Satin River|Silt Cassette|Soft Pressure|Violet Bow Arc|Honeyed Poly Room|Mellow Canopy|Ochre Observatory|Palm Almanac|Deep Tundra|Noctiluca|Tape Sleepwalk|Warm Current Chords|Basalt Steps|Candle Drift|Bamboo Estuary|Dust Ritual|Warm Shelter|Saw Cathedral|Weathered Choir|Four Bows By Firelight|Night Transit|Saw Lantern Hours|Quiet Arrival|Held Breath|Sub Lantern|Clockwork Fern|Tape Constellation|Ember Chamber|Warm Current|Dust Afterglow|Slow Organ Prayer|Saltglass Drift|Six Skins|Blue Cavern|Apricot Night Bus|Dust Archive|Saltwind Cathedral|Copper Motor|Noise Forest|Nylon Courtyard|Clay Skipping|Midnight Soil|Wooden Clocks|Cedar Glow Hours|Breathing Vault|Clay Dub Step|Broken Fern|Reed Observatory|Bamboo Breath Quartet|Neon Moss|Silt Telegraph|Soft Canopy|Odd Tide|Snowglass|Kiln Dub|Basalt Motor|Moon Meadow|Courtyard Conversations|Ancient Air|Copper Voltage|Midnight Harmonium|Low Organ Embers|Mallets Under Ochre|Skipping Stones|Wind Atlas|Night Valve|Lantern Current|Clay Planetarium|Uneven Tide|Saffron Current|Felt Observatory|Clay Ensemble|Moss in Seven|Reed Sanctuary|Earth Current|Pale Currents|Clay Key Conversation|Soft Static|Cellar Sub Garden|Skin In The Mist|Viola Lantern Dusk|Tilted Rain|Wooden Atrium|Woolen Pulse|Low Drum Circle|Still Horizon|Ember Tape Dusk|Hands on Terracotta|Palmwood Steps|Submerged Sun|Broken Compass|Walnut Courtyard|Reed And River|Soft Industry|Glass River|Dawn Without Edges|Loose Gravity|Pizzicato Rain Room|Blue Meditation|Clay Polymeter|Velour Transit|Fractal Steps|Terracotta Orbit|Under Glass|Bellows At First Light|Velour Pressure|Palm Circle|Still Water|Warm Circuit|Distant Shelter|Night Conveyor|White Coast|Low Lantern|Wooden Aurora|Night Hearth|Hearth Bass Lullaby|Ember Veil|Pastel Stream|Understory Cello|Cedar Hearth|Signal Marsh|Hollow Valley|Cloud Chamber|Palm Current|Polyrhythm Bay|Wood and Hide|Breathing Room|Obsidian Tide|Stone Language|Willow Haze|Rosin And Paper|Lowland Dub|Afterimage Dub|Beneath the Ice|Deep Floor Choir|Clay Basin|Moss Eclipse|Cassette Orchard|Open Clearing|Amber Rest|Quiet Hands|Ebb Circuit|Moonlit Wool|The Quiet Library|Four Floors Below|Silt in Glass|Paper Breaks|Porcelain Tide|Breath Garden|Paper Constellation|Quiet Lanterns|Cello Parlour Night|Soft Current|Glass Wings|Attic Pulse|Cedar Sub Chorale|Cedar Rain|Cedar Comets|Shifting Cells|Honey Tine Session|Ochre Procession|Velvet Observatory|Copper Step|Hands Into Clouds|Tidal Roots|Evening Paper|Dustlight Caravan|Salt Film|Tiny Constellation|Velour Dawn|Tape Hum Evening|Woolen Steps|Deep Saw Tide|Stone Chimes|Pollen Cathedral|Pebbles In Felt|Cedar After Rain|Copper Grove|Distant Tide|Ribbon Orchard|Moss Resonance|Ember Valley|Felt Labyrinth|Coral Pulse|Return Home|Willow Cloister|Mica Drift|Tobacco Dub Club|Woodland Bells|Ensemble Glow Morning|Aerial Grove|Tidepool Choir|Seed Dispersal|Warm Transit|Violet Harmonics|Branching Paths|Submerged Engine|Silver Marsh|Dust In Sunlight|Hearth Post Office|Mycelium Drift|Soft Solstice|Velvet Sundial|Glass Orchard|Deep Meridian|Bowed Dawn Haze|Silt Meditation|Blue Hour Choir|Quartz Footpath|Murmur Reef|Rubber Current|Linen Horizon|Rainforest Dew|Paper Lanterns|Copper Silk Rain|Tidal Chapel|Moss Substation|Shoreline Radio|Crackle Estuary|Dawn Ritual|Sunlit Path|Bell Orchard|Cotton Current|Cedar Rainfall|Morning Orbit|Salt Echo|A Window Left Open|Amber Stillness|Slow Saw Strings|Amber Arpeggio|Cedar Lantern|Root Network|Terracotta Relay|Willow Shelter|Night Orchard|Living Sand|Cedar Sleep|Cloud Atlas|Still Lake|Amber Fog|Round Bass Lanterns|Floating Petals|Honey Dusk|Glass Monsoon|Blue Canopy|Quiet Orchard|Woodland Prayer|Luminous Rest|Piano in the Moss|Blank Biome|Tidal Semaphore|Petals After Rain|Willow Waltz|Blue Hour Bloom|Lanterns Upstream".split("|")      # (read off its screen, OCR checked by eye; its list stops at both ends, 300 scenes; 2.4: its catalog's browse_order, checked against the screens)
# ZEN-1 has three scenes in a cycle; it powers on on Sakura, one step on is Koi, then Hotaru.
LABELS["zen1"] = ["Sakura", "Koi", "Hotaru"]
PATCHES["vector37"] = """NEBULA PAD|ORBIT BASS|GLASS BELLS|TALKING|DEEP DRONE|PLUCK STEP|SYNC LEAD|SPACE STATION|WAVE ORBIT|PPG GLASS|SPIRO PAD|ACID BASS|KALIMBA|STAR LEAD|TIDE DRONE|METAL PERC|WARM STRINGS|PWM PAD|CHOIR AAH|DRAWBAR ORGAN|E.PIANO|HARP|MARIMBA|MUSIC BOX|SUB BASS|FM BASS|BASS SEQ|SAW ARP|BRASS SWELL|FLUTE LEAD|NIGHT WIND|DRUM KIT""".split("|")
# DUB-1 and AMB-1: the Presets knob picks the piece, eight in a cycle (read off the screens). FoMni-1: it moves the key,
# C up to F# (and stops there). X0X: the pattern, P1..P32 (stops). LOOM-8: the knob picks the T1 kit's sound to edit,
# not a patch: only the power-on state is listed. SLOOP: its bank (ui.c BANK, FELUCCA_SLICE off: 153, then it wraps),
# loaded into track 1. Melodee: the selected track's engine presets, then the next engine: steps (not measured).
LABELS["dub"] = "Basic|Chamber|Steppers|Fog|Concrete|Night Drive|Pressure|Haze".split("|")
LABELS["amb"] = "Garden|Departures|Voices|Afternoon|Night Bus|Shoreline|Glass|Tides".split("|")
LABELS["fomni"] = ["Key " + k for k in "C|C#|D|Eb|E|F|F#".split("|")]
LABELS["x0x"] = ["Pattern P%d" % (i + 1) for i in range(32)]
LABELS["loom"] = ["Power-on"]
PATCHES["sloop"] = "808 BOOM|808 DIRTY|808 SLIDE|SUB BASS|PLUGG BASS|REESE|WOBBLE|ACID 303|FM BASS|CZ BASS|FAT BASS|FUNK BASS|WOW BASS|GB BASS|UP BASS|DEEP BASS|ROUND BASS|BASS GTR|MONO BASS|PLUCK BASS|NES BASS|SAW BASS|RHODES|DX RHODES|WURLI|M1 PIANO|AFRO KEYS|GRAND PNO|DUSTY PNO|LOFI KEYS|SOFT KEYS|CLAV|TINE EP|FM GRAND|SOUL ORGAN|GOSPEL|JAZZ ORGAN|DIRTY B3|HOUSE ORGN|DRAWBARS|ACCORDION|ROCK ORGAN|CHAPEL|REGGAE ORG|WARM PAD|SAW PAD|GLASS PAD|DARK STR|CZ STRING|ATMOS PAD|LOFI CLOUD|VIBE HAZE|CHOIR AAH|SOUL OOH|SOFT PAD|ENSEMBLE|STR CLOUD|SHIMMER|DRONE|BOWED MTL|WIND|CELLO BOW|GLASS BOWL|OCEAN|CZ PAD|VOX PAD|PNO FREEZE|HORN CLOUD|SINE PAD|PULSE PAD|SUPERSAW|G-FUNK LD|SYNC LEAD|HOOVER|TALKBOX|GAME LEAD|LOFI FLUTE|FLUTE DUST|FAT LEAD|PAN FLUTE|HARMONICA|NZ ARCADE|WAVE LEAD|CZ LEAD|ROBOT|PWM LEAD|SQR LEAD|TRAP PLUCK|RESO PLUCK|PLUGG BELL|TRAP BELL|MUSIC BOX|KALIMBA|MARIMBA|VIBES|8BIT ARP|GLASS BELL|WOOD BARS|NYLON PICK|HARP|STEEL DRUM|GLOCKEN|CELESTA|XYLOPHONE|STR PLUCK|SITAR|PHYS HARP|BELL TREE|MODAL BAR|THUMB PNO|NYLON GTR|STEEL GTR|MUTED GTR|KOTO|BANJO|TANPURA|CHIMES|BIG BELL|VIBRA BAR|STEEL PAN|WOOD BLOCK|1BIT BEEP|CZ RESO|TUBE BELL|FM PLUCK|MIN STAB|MIN7 STAB|RAVE STAB|DUB CHORD|SYN BRASS|CZ BRASS|HORN STAB|STRING STB|BRASS SECT|80S POLY|CHIP CHORD|POWER STAB|SCRATCH|GM KIT|HAND DRUM|MEMB TOMS|RAIN|NZ METAL|TABLA|CONGA|TIMPANI|VINYL|HISS|RISER|NZ SNARE|BITCRUSH|RADIO|CHIP NOISE".split("|")
DIGITS = {"coralflower": 3, "vector37": 2, "fmini": 3, "felucca": 2, "choralroot": 2, "grimm": 2}
BASE = {"fmini": 0, "choralroot": 0}
OFFSET = {"grimm": 1}                                     # the Presets value of the first patch (steps from power-on; default 0)                                       # the number of the first patch on the firmware's screen (default 1)                 # the width of the patch number in the label (they sort alphabetically)
COUNT = {"fmini": 200, "felucca": 71, "coralflower": 51, "vector37": 32, "choralroot": 26, "echofield": 31, "grimm": 44, "mutabledreams": 300, "zen1": 3,
         "dub": 8, "amb": 8, "fomni": 7, "x0x": 32, "loom": 1, "sloop": 153}
LABEL = {"fmini": "Patch", "felucca": "Patch"}
DEFAULT_COUNT = 16
for fid, (uri, slots, groups) in param_uris.items():
    _, pp = param_ports(uri, slots)
    comment = ("%s on FM1Player: the %s firmware, its parameters as controls (they follow the firmware: its panel, "
               "its patches). The patches are the presets." % (NAMES.get(fid, fid), NAMES.get(fid, fid)))
    open(os.path.join(os.path.dirname(os.path.abspath(out_path)), "fm1player_%s.ttl" % fid), "w").write(
        plugin_ttl(uri, "FM1Player %s" % NAMES.get(fid, fid), comment, groups, pp))

if ids != ["none"]:
    outdir = os.path.dirname(os.path.abspath(out_path))
    pre = ("@prefix lv2:   <http://lv2plug.in/ns/lv2core#> .\n@prefix rdfs:  <http://www.w3.org/2000/01/rdf-schema#> .\n"
           "@prefix pset:  <http://lv2plug.in/ns/ext/presets#> .\n@prefix state: <http://lv2plug.in/ns/ext/state#> .\n")
    plug = "<urn:fm1player:lv2>"
    ttl = pre
    man = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "manifest.ttl")).read() + "\n@prefix pset:  <http://lv2plug.in/ns/ext/presets#> .\n"
    for fi, fid in enumerate(ids):
        bank = "<urn:fm1player:bank:%s>" % fid
        plugs = plug + (" , <%s>" % param_uris[fid][0] if fid in param_uris else "")   # (the firmware's own URI too)
        ttl += "\n%s a pset:Bank ; lv2:appliesTo %s ; rdfs:label \"%s\" .\n" % (bank, plugs, NAMES.get(fid, fid))
        n = COUNT.get(fid, DEFAULT_COUNT)
        for k in range(n):
            uri = "<urn:fm1player:preset:%s:%03d>" % (fid, k)
            lab = LABELS[fid][k] if fid in LABELS else ("%0*d %s" % (DIGITS.get(fid, 3), k + BASE.get(fid, 1), PATCHES[fid][k])) if fid in PATCHES else ("%s %02d" % (LABEL.get(fid, "Step"), k))
            ttl += ("%s a pset:Preset ; lv2:appliesTo %s ; pset:bank %s ; rdfs:label \"%s\" ;\n"
                    "    state:state [ <urn:fm1player:lv2#firmware_id> \"%s\" ; <urn:fm1player:lv2#firmware> %d ; <urn:fm1player:lv2#patch> %d ] .\n"
                    % (uri, plugs, bank, lab, fid, fi, k + OFFSET.get(fid, 0)))

    # The banks and presets are declared in manifest.ttl too (the LV2 preset convention): lilv 0.28 (Alpine / Nura) relates a
    # plugin to its presets only through the manifest, and zynthian found none when they were only in presets.ttl.
    for fid, (uri, slots, groups) in param_uris.items():   # the firmwares' own URIs: the same binary and widget
        man += ("\n<%s>\n    a lv2:Plugin ;\n    lv2:binary <fm1player.so> ;\n    rdfs:seeAlso <fm1player_%s.ttl> ,\n"
                "                 <presets.ttl> ;\n    ui:ui <http://zynthian.org/zyngui/fm1player> .\n" % (uri, fid))
    for fi, fid in enumerate(ids):
        plugs = "<urn:fm1player:lv2>" + (" , <%s>" % param_uris[fid][0] if fid in param_uris else "")
        # (lv2:appliesTo here too: zynthian finds a plugin's banks through it; without it, it shows the presets' bank URIs)
        man += ("\n<urn:fm1player:bank:%s> a pset:Bank ; lv2:appliesTo %s ; rdfs:label \"%s\" ;\n"
                "    rdfs:seeAlso <presets.ttl> .\n" % (fid, plugs, NAMES.get(fid, fid)))
        for k in range(COUNT.get(fid, DEFAULT_COUNT)):
            man += "<urn:fm1player:preset:%s:%03d> a pset:Preset ; lv2:appliesTo %s ; rdfs:seeAlso <presets.ttl> .\n" % (fid, k, plugs)
    open(os.path.join(outdir, "presets.ttl"), "w").write(ttl)
    open(os.path.join(outdir, "manifest.ttl"), "w").write(man)
    print("banks:", len(ids), "presets:", sum(COUNT.get(i, DEFAULT_COUNT) for i in ids))
