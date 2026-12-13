#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Ronald Summers and contributors
# Builds FM-1 firmware cores (*.fm1core) on Linux from FM1VST (https://github.com/Quixotic7/FM1VST) into ./cores.
# FM1VST's own build is for macOS and Windows; this uses its core recipes (core-glue/*/core*.cmake,
# cmake/FM1Cores.cmake) with two Linux adjustments, made on a copy: a linker version script for the exported symbols
# (fm1core_get and fm1core.h's optional fm1core_* ones), and a no-op os/lock.h (the core contract runs every core on
# one thread, so the macOS lock has nothing to exclude).
#
#   sh build_cores.sh                      choralroot coralflower felucca fmini grimm frodhes ghoulbox jiant minitone
#                                          obervave skiff echofield mightyarp mutabledreams vector37 zen1
#   sh build_cores.sh choralroot fmini     only those
#   sh build_cores.sh myid=felucca_web/core_myid.cmake:cores-submodule-name    any other FM1VST core
# Needs: git cmake build-essential python3 python3-pil python3-fonttools   (apt install ...)
# On musl (Alpine): libucontext-dev (linked automatically), and a Pillow with raqm: Alpine's py3-pillow rebuilt with
# libraqm-dev (raqm support; the stock package lacks it)
# The sources: FM1VST and each firmware at the commits pinned in firmware-sources.txt (tools/fetch_sources.sh).
# FM1VST_SRC=/path uses an existing FM1VST checkout instead of cloning one next to this script.
# FM1_NO_FETCH=1: no git: the trees are already in place (firmware-sources.txt's paths), e.g. from source archives.
# CPPFLAGS, CFLAGS, CXXFLAGS, LDFLAGS: added to cmake's (distribution hardening)
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
SRC=${FM1VST_SRC:-$HERE/fm1vst-src}
BLD=$HERE/cores-build
sh "$HERE/tools/fetch_sources.sh" fm1vst
[ $# -gt 0 ] || set -- choralroot coralflower felucca fmini grimm frodhes ghoulbox jiant minitone obervave skiff \
                       echofield mightyarp mutabledreams vector37 zen1
CMAKES=""; SUBS=""; PINNED=""
for a in "$@"; do
    case "$a" in
        choralroot)  C=choralroot/core_choralroot.cmake; S=ChoralRootFM1 ;;
        coralflower) C=choralroot/core_coralflower.cmake; S=CoralFlower ;;
        felucca)     C=felucca_web/core_felucca.cmake; S=Felucca ;;
        fmini)       C=felucca_web/core_fmini.cmake; S=fmini-1 ;;
        grimm)       C=dinghy/core_grimm.cmake; S=grimm ;;
        frodhes)     C=dinghy/core_frodhes.cmake; S=frodhes ;;
        ghoulbox)    C=felucca_web/core_ghoulbox.cmake; S=ghoulbox-fm1-dungeon-synth ;;
        jiant)       C=felucca_web/core_jiant.cmake; S=JIANT ;;
        minitone)    C=felucca_web/core_minitone.cmake; S=Mini-Tone ;;
        obervave)    C=dinghy/core_obervave.cmake; S=obervave ;;
        skiff)       C=felucca_web/core_skiff.cmake; S=skiff ;;
        echofield)   C=fm1base/core_echofield.cmake; S=echofield-fm1 ;;
        mightyarp)   C=fm1base/core_mightyarp.cmake; S=FM1-Mighty-Arp ;;
        mutabledreams) C=fm1base/core_mutabledreams.cmake; S=mutable-dreams ;;
        vector37)    C=speak37/core_vector37.cmake; S=Vector37 ;;
        zen1)        C=plat/core_zen1.cmake; S=zen-1 ;;
        *=*:*)       C=${a#*=}; C=${C%%:*}; S=${a##*:} ;;
        *) echo "unknown core $a"; exit 1 ;;
    esac
    CMAKES="$CMAKES;$C"
    case "$a" in *=*) SUBS="$SUBS cores/$S" ;; *) PINNED="$PINNED $a" ;; esac
    # the glue folder's other cores are not built here, but a family's .cmake may read a shared submodule
done
# the firmware sources at their pinned commits (with their own submodules: Felucca-Engines); any other FM1VST core:
# its submodule as FM1VST records it
[ -z "$PINNED" ] || sh "$HERE/tools/fetch_sources.sh" $PINNED
[ -n "${FM1_NO_FETCH:-}" ] || for s in $SUBS; do
    (cd "$SRC" && GIT_LFS_SKIP_SMUDGE=1 git submodule update --init --depth 1 "$s")
    (cd "$SRC/$s" && [ -f .gitmodules ] && GIT_LFS_SKIP_SMUDGE=1 git submodule update --init --depth 1 --recursive || true)
done
# a build tree of symlinks to FM1VST, with a patched copy of the cmake recipe and a minimal top level
rm -rf "$BLD"; mkdir -p "$BLD/shim/os"
for d in cores core-glue core-api engine tests tools LICENSE; do ln -s "$SRC/$d" "$BLD/$d"; done
cp -r "$SRC/cmake" "$BLD/cmake"
# (fm1core_get, and the optional module symbols of fm1core.h a core defines: fm1core_label, fm1core_audio_out, ..)
printf '{ global: fm1core_*; local: *; };\n' > "$BLD/fm1core.map"
cat > "$BLD/shim/os/lock.h" <<'EOT'
/* SPDX-License-Identifier: GPL-3.0-only: <os/lock.h> for Linux: a core runs on one thread (fm1core.h), nothing to exclude */
#pragma once
typedef int os_unfair_lock;
#define OS_UNFAIR_LOCK_INIT 0
static inline void os_unfair_lock_lock(os_unfair_lock *l) { (void)l; }
static inline void os_unfair_lock_unlock(os_unfair_lock *l) { (void)l; }
static inline _Bool os_unfair_lock_trylock(os_unfair_lock *l) { (void)l; return 1; }
EOT
python3 - "$BLD/cmake/FM1Cores.cmake" <<'EOT'
import sys
p = sys.argv[1]; s = open(p).read()
# the exported symbols: macOS lists them (-exported_symbol), Linux takes a version script
old = '    if(APPLE)\n        target_link_options(${id}_core PRIVATE -Wl,-exported_symbol,_fm1core_get\n'
assert s.count(old) == 1, "FM1Cores.cmake changed upstream: the link line was not found"
i = s.index('    endif()\n', s.index(old)) + len('    endif()\n')
s = s[:i] + ('    if(NOT APPLE AND NOT WIN32)\n'
             '        target_link_options(${id}_core PRIVATE -Wl,--version-script=${FM1_CORE_MAP})\n    endif()\n') + s[i:]
# the core's commit: FM1_COMMIT_<id> (from firmware-sources.txt) when given, so a tree without git data has one too
old = '    execute_process(COMMAND git -C ${src} rev-parse HEAD'
assert old in s, "FM1Cores.cmake changed upstream: the commit lookup was not found"
s = s.replace(old, '    if(DEFINED FM1_COMMIT_${id})\n        set(commit "${FM1_COMMIT_${id}}")\n        set(_rc 0)\n    else()\n'
              '    execute_process(COMMAND git -C ${src} rev-parse HEAD', 1)
old = 'ERROR_QUIET RESULT_VARIABLE _rc)\n'
i = s.index(old, s.index('if(DEFINED FM1_COMMIT_${id})')) + len(old)
s = s[:i] + '    endif()\n' + s[i:]
open(p, "w").write(s)
EOT
cat > "$BLD/CMakeLists.txt" <<'EOT'
cmake_minimum_required(VERSION 3.22)
project(FM1Cores C CXX)
find_library(MATH_LIB m)
option(FM1_PUBLIC_BUILD "" OFF)
set(FM1_CORE_MAP ${CMAKE_SOURCE_DIR}/fm1core.map)
include(cmake/FM1Cores.cmake)
include(cmake/FM1Rfm1.cmake)   # (the recipes' fm1_add_rfm1: a no-op without FM1_RFM1)
set(FM1_EXTRA_CORE_IDS "")
foreach(_f ${CORES})
    include(${CMAKE_SOURCE_DIR}/core-glue/${_f})
endforeach()
message(STATUS "cores: ${FM1_CORE_IDS}")
EOT
# musl (Alpine, postmarketOS / Nura) has no getcontext / makecontext / swapcontext: the FM1VST cores that use them link
# libucontext (Alpine: libucontext-dev). --no-as-needed keeps it a DT_NEEDED of the core, which is dlopen()ed later.
UCTX=""
if [ -z "${FM1_NO_UCONTEXT:-}" ] && { ldd --version 2>&1 | grep -qi musl; }; then
    UCTX="-Wl,--no-as-needed -lucontext"
fi
# each pinned core's commit (FM1Cores.cmake would ask git, which a tree from an archive has not)
COMMITS=""
for a in $PINNED; do
    COMMITS="$COMMITS -DFM1_COMMIT_$a=$(awk -v c="$a" '$1 == c { print $4; exit }' "$HERE/firmware-sources.txt")"
done
cmake -S "$BLD" -B "$BLD/b" -DCMAKE_BUILD_TYPE=Release -DCR_PYTHON="$(command -v python3)" -DFM1_GOLDEN_CHECKS=OFF \
      $COMMITS \
      "-DCORES=${CMAKES#;}" "-DCMAKE_C_FLAGS=${CPPFLAGS:-} ${CFLAGS:-} -I$BLD/shim" \
      "-DCMAKE_CXX_FLAGS=${CPPFLAGS:-} ${CXXFLAGS:-} -I$BLD/shim" \
      "-DCMAKE_SHARED_LINKER_FLAGS=${LDFLAGS:-} $UCTX" "-DCMAKE_MODULE_LINKER_FLAGS=${LDFLAGS:-} $UCTX"
TARGETS=""
for a in "$@"; do id=${a%%=*}; TARGETS="$TARGETS ${id}_core"; done
cmake --build "$BLD/b" --target $TARGETS -j"$(nproc)"
mkdir -p "$HERE/cores"
cp "$BLD"/b/cores/*.fm1core "$HERE/cores/"
echo "cores in $HERE/cores:"; ls "$HERE/cores"
