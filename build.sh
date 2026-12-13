#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Ronald Summers and contributors
# Builds FM1Player with the firmwares you choose: downloads each firmware from its own repository (at the commit pinned in
# firmware-sources.txt; FM1_NO_FETCH=1: no download, the trees are already at its paths), builds it as a core, then the
# plugin bundle. The Firmware port lists exactly the
# cores built here.
#   sh build.sh                      all of them (sh build.sh --list)
#   sh build.sh zen1 grimm           only those
#   sh build.sh --list               the names
# Needs: git build-essential cmake python3 python3-pil python3-fonttools lv2-dev   (apt install ...)
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
VST="choralroot coralflower felucca fmini grimm frodhes ghoulbox jiant minitone obervave skiff"
EXTRA="echofield mightyarp mutabledreams vector37 zen1"
if [ "$1" = "--list" ]; then echo $VST $EXTRA; exit 0; fi
[ $# -gt 0 ] || set -- $VST $EXTRA
V=""; E=""
for a in "$@"; do
    case " $VST " in *" $a "*) V="$V $a"; continue ;; esac
    case " $EXTRA " in *" $a "*) E="$E $a"; continue ;; esac
    echo "unknown firmware '$a' (sh build.sh --list)"; exit 1
done
cd "$HERE"
mkdir -p cores; rm -f cores/*.fm1core               # (the bundle offers what is built now, and nothing left over)
[ -z "$V" ] || sh build_cores.sh $V
[ -z "$E" ] || sh build_extra_cores.sh $E
rm -f cores/*.shim.o
make bundle
echo
echo "Built: build/fm1player.lv2  (firmwares:$V$E)"
