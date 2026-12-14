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
#   sh build.sh --gated              the gated ones: their licence is not settled (README "Gated firmwares";
#                                    firmware-sources.txt's "#gated" lines). They are built by default;
#   FM1_GATED=0 sh build.sh ...      or sh build.sh --no-gated ...: leaves them out (--list too, and naming one fails)
# Needs: git build-essential cmake python3 python3-pil python3-fonttools lv2-dev   (apt install ...)
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
ALL="choralroot coralflower felucca fmini grimm frodhes ghoulbox jiant minitone obervave skiff echofield mightyarp
     mutabledreams vector37 zen1 dub fomni amb melodee sloop x0x loom"
GATED=$(sed -n 's/^#gated[[:space:]]\{1,\}\([^[:space:]]\{1,\}\).*/\1/p' "$HERE/firmware-sources.txt" | tr '\n' ' ')
if [ "$1" = "--no-gated" ]; then FM1_GATED=0; shift; fi
if [ "$1" = "--gated" ]; then echo $GATED; exit 0; fi
if [ "${FM1_GATED:-1}" = 0 ]; then
    A=""; for a in $ALL; do case " $GATED " in *" $a "*) ;; *) A="$A $a" ;; esac; done; ALL=$A
fi
if [ "$1" = "--list" ]; then echo $ALL; exit 0; fi
[ $# -gt 0 ] || set -- $ALL
V=""
for a in "$@"; do
    case " $(echo $ALL) " in *" $a "*) V="$V $a"; continue ;; esac
    case " $GATED " in *" $a "*) echo "'$a' is gated and left out (FM1_GATED=0 / --no-gated)"; exit 1 ;; esac
    echo "unknown firmware '$a' (sh build.sh --list)"; exit 1
done
cd "$HERE"
mkdir -p cores; rm -f cores/*.fm1core               # (the bundle offers what is built now, and nothing left over)
sh build_cores.sh $V
make bundle
echo
echo "Built: build/fm1player.lv2  (firmwares:$V)"
