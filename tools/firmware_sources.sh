#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# The corresponding source of the built cores, for a binary release (GPL-3.0 section 6) (make bundle runs it).
#   sh tools/firmware_sources.sh SOURCES_TXT [TARBALL.tar.xz]
# SOURCES_TXT: each firmware source tree of the cores in ./cores (all of them if none is built yet), with its repository
# and commit, from firmware-sources.txt: no git trees needed (packagers build from archives). TARBALL: those trees, as
# build.sh put them (fm1vst-src/), without their git data. The build scripts (and the patches they apply)
# are this repository's own sources.
set -e
HERE=$(cd "$(dirname "$0")/.." && pwd)
out=$1; tarball=$2
[ -n "$out" ] || { echo "usage: $0 SOURCES_TXT [TARBALL.tar.xz]" >&2; exit 1; }
case "$out" in /*) ;; *) out=$PWD/$out ;; esac
case "$tarball" in /*|"") ;; *) tarball=$PWD/$tarball ;; esac
cd "$HERE"
# the firmwares built (FM1VST's recipes when any of its cores is), or all
built=$(ls cores/*.fm1core 2>/dev/null | sed 's,.*/,,; s,\.fm1core$,,' | tr '\n' ' ')
sel=$(awk -v built=" $built" '
    /^#/ || NF < 4 { next }
    { core[NR] = $1; under[$1] = $2 }
    END {
        n = split(built, b, " ")
        for (i = 1; i <= n; i++) if (b[i] in under) { want[b[i]] = 1; any = 1; if (under[b[i]] ~ /^fm1vst-src\//) want["fm1vst"] = 1 }
        for (c in under) if (!any || want[c]) print c
    }' firmware-sources.txt | tr '\n' ' ')
{
    echo "FM1Player $(cat VERSION): sources of the firmware cores in this bundle (cores/*.fm1core)."
    echo "Each firmware keeps its own licence (see NOTICE and the LICENSE files in each source tree)."
    [ -z "$tarball" ] || echo "The source trees are published next to this bundle as $(basename "$tarball")."
    echo
    # as: path  repository  commit
    awk -v sel=" $sel" '/^#/ || NF < 4 { next } index(sel, " " $1 " ") { printf "%-60s %s %s\n", $2, $3, $4 }' \
        firmware-sources.txt
} > "$out"
if [ -n "$tarball" ]; then
    trees=$(awk -v sel=" $sel" '/^#/ || NF < 4 { next } index(sel, " " $1 " ") { print $2 }' firmware-sources.txt)
    for t in $trees; do [ -n "$(ls -A "$t" 2>/dev/null)" ] || { echo "$t is missing: run build.sh first" >&2; exit 1; }; done
    # only the built ones' trees: a top folder's other trees inside it (the pin lines of cores not built, e.g. the gated
    # ones under FM1_GATED=0, and FM1VST's other submodules in fm1vst-src/cores/, which a dev checkout may hold) stay out
    excl=$(awk -v sel=" $sel" '/^#/ || NF < 4 { next } !index(sel, " " $1 " ") { print $2 }' firmware-sources.txt)
    for d in fm1vst-src/cores/*/; do
        d=${d%/}; [ -d "$d" ] || continue
        echo "$trees" | grep -qxF "$d" || excl="$excl $d"
    done
    set --
    for d in $excl; do set -- "$@" --exclude="$d"; done
    cp "$out" SOURCES.txt.tmp
    # (the trees: their top folders, which hold the submodules)
    tar --exclude=.git --anchored "$@" --transform 's,^SOURCES.txt.tmp$,SOURCES.txt,' -cJf "$tarball" SOURCES.txt.tmp \
        $(echo "$trees" | awk '{ for (i in t) if (index($0, i "/") == 1) next; t[$0]; print }')
    rm -f SOURCES.txt.tmp
fi
echo "$out${tarball:+, $tarball}"
