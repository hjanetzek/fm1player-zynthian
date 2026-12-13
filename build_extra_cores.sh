#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Ronald Summers and contributors
# Builds five more cores into ./cores, from each firmware's own source, at the commits pinned in firmware-sources.txt:
#   echofield     https://github.com/Philip-Bos/echofield-fm1   (fm1-base app: its browser emulator, built natively)
#   mightyarp     https://github.com/NickCulbertson/FM1-Mighty-Arp (same)
#   mutabledreams https://github.com/kidbee85-beep/mutable-dreams (same)
#   vector37      https://github.com/genkigenki/Vector37        (its FM-1 panel simulation)
#   zen1          https://github.com/aceyprime/zen-1            (its firmware app + a platform layer)
#   sh build_extra_cores.sh                 all five
#   sh build_extra_cores.sh zen1 vector37   only those
# Needs: git build-essential python3 python3-pil python3-fonttools   (apt install ...)
# FM1_NO_FETCH=1: no git: the trees are already in extra-src/ (firmware-sources.txt's paths), e.g. from source archives.
# CPPFLAGS, CFLAGS, LDFLAGS: added to the compiles and links (CC: the compiler)
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
SRC=$HERE/extra-src
OUT=$HERE/cores
mkdir -p "$SRC" "$OUT"
[ $# -gt 0 ] || set -- echofield mightyarp mutabledreams vector37 zen1

CC=${CC:-cc}
# fetch CORE: its pinned trees (tools/fetch_sources.sh); sets COMMIT (the firmware's pinned commit) and SHORT
fetch() {
    sh "$HERE/tools/fetch_sources.sh" "$1"
    COMMIT=$(awk -v c="$1" '$1 == c { print $4; exit }' "$HERE/firmware-sources.txt"); SHORT=$(echo "$COMMIT" | cut -c1-7)
}

for c in "$@"; do
    echo "== $c"
    case "$c" in
    echofield)
        fetch echofield
        python3 "$HERE/webcore/build_webcore.py" "$SRC/echofield" echofield "Echofield" "$SHORT" \
            "https://github.com/Philip-Bos/echofield-fm1" "MIT AND MPL-2.0" "$OUT" \
            "Echofield by Philip Bos (MIT). Built on fm1-base and felucca-bsp (MPL-2.0); fonts SIL OFL 1.1."
        ;;
    mightyarp)
        fetch mightyarp
        python3 "$HERE/webcore/build_webcore.py" "$SRC/mightyarp" mightyarp "Mighty Arp" "$SHORT" \
            "https://github.com/NickCulbertson/FM1-Mighty-Arp" "MPL-2.0" "$OUT" \
            "Mighty Arp by Nick Culbertson (Moby Pixel), MPL-2.0. Built on fm1-base (Charles Vestal) and felucca-bsp (Hugelton Instruments), MPL-2.0; fonts Barlow Semi Condensed and Terminus, SIL OFL 1.1."
        ;;
    mutabledreams)
        fetch mutabledreams
        W=$SRC/mutabledreams/build-wasi; mkdir -p "$W/bin"
        cp "$HERE/webcore/emcc_native.py" "$W/bin/clang"; cp "$HERE/webcore/emcc_native.py" "$W/bin/clang++"
        chmod +x "$W/bin/clang" "$W/bin/clang++"
        DEFS="-DFM1WEB_ID=\"mutabledreams\"|-DFM1WEB_NAME=\"Mutable Dreams\"|-DFM1WEB_VERSION=\"$SHORT\"|-DFM1WEB_URL=\"https://github.com/kidbee85-beep/mutable-dreams\"|-DFM1WEB_LICENSE=\"GPL-3.0-only AND MIT AND MPL-2.0\"|-DFM1WEB_CREDITS=\"Mutable Dreams by kidbee85-beep (GPL-3.0-only). Includes Mutable Instruments Plaits, Rings and Elements by Emilie Gillet (MIT); fm1-base and felucca-bsp (MPL-2.0); Nunito (SIL OFL 1.1).\""
        # (the build's last step, the wasm post-link, reports a missing app: the core is already written by then)
        WASI_SDK="$W" FM1WEB_SHIM="$HERE/webcore/fm1web_shim.c" FM1WEB_API="$HERE" FM1WEB_OUT="$OUT" FM1WEB_DEFS="$DEFS" \
            python3 "$SRC/mutabledreams/tools/build_local.py" web || true
        if [ ! -f "$OUT/mutabledreams.fm1core" ]; then
            echo "error: mutabledreams.fm1core was not produced" >&2
            exit 1
        fi
        ;;
    vector37)
        fetch vector37
        V=$SRC/vector37; mkdir -p "$V/build/gen"
        python3 "$V/tools/gen_tables.py" "$V/build/gen/mk_tables.h" >/dev/null
        python3 "$V/tools/gen_font.py" "$V/build/gen/felucca_font.h" >/dev/null
        $CC -shared -fPIC -O2 ${CPPFLAGS:-} ${CFLAGS:-} -std=gnu11 -w -fvisibility=hidden -DV37_VERSION="\"$SHORT\"" \
            -DV37_URL='"https://github.com/genkigenki/Vector37"' -I"$V/build/gen" -I"$V/tests" -I"$V/firmware/src" -I"$HERE" \
            ${LDFLAGS:-} -o "$OUT/vector37.fm1core" "$HERE/webcore/fm1v37_shim.c" -lm
        ;;
    zen1)
        fetch zen1
        Z=$SRC/zen1; mkdir -p "$Z/build/gen"
        python3 "$Z/tools/gen_font.py" "$Z/build/gen/felucca_font.h" >/dev/null
        $CC -shared -fPIC -O2 ${CPPFLAGS:-} ${CFLAGS:-} -ffp-contract=off -std=gnu99 -w -fvisibility=hidden -DOM_HOST -DFM_HOST -DZEN1_VERSION='"1.2"' \
            -DZEN1_URL='"https://github.com/aceyprime/zen-1"' -I"$Z" -I"$Z/firmware/src" -I"$Z/firmware/src/dsp" \
            -I"$Z/build/gen" -I"$HERE" ${LDFLAGS:-} -o "$OUT/zen1.fm1core" "$HERE/zen1core/zen1_core.c" "$Z/firmware/src/dsp/fumi.c" -lm
        ;;
    *) echo "unknown core $c"; exit 1 ;;
    esac
done
rm -f "$OUT"/*.shim.o
ls -l "$OUT"/*.fm1core
