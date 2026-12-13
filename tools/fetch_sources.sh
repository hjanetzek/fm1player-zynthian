#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Puts the firmware sources of the given cores (firmware-sources.txt: the trees, at the pinned commits) where the build
# scripts expect them: a shallow fetch of each pinned commit, skipped when the tree is already at it.
#   sh tools/fetch_sources.sh fm1vst choralroot ...
# FM1_NO_FETCH=1: no git at all: only checks that each tree is already in place (packagers: source archives, offline).
# FM1VST_SRC=/path: FM1VST's tree (fm1vst-src/ in the pin file) is there; an existing checkout there is left as it is.
set -e
HERE=$(cd "$(dirname "$0")/.." && pwd)
PINS=$HERE/firmware-sources.txt
for c in "$@"; do
    grep -q "^$c[[:space:]]" "$PINS" || { echo "fetch_sources: $c is not in firmware-sources.txt" >&2; exit 1; }
    grep "^$c[[:space:]]" "$PINS" | while read -r core path url commit; do
        case "$path" in fm1vst-src|fm1vst-src/*) dir=${FM1VST_SRC:-$HERE/fm1vst-src}${path#fm1vst-src} ;; *) dir=$HERE/$path ;; esac
        if [ -n "${FM1_NO_FETCH:-}" ]; then
            [ -n "$(ls -A "$dir" 2>/dev/null)" ] || { echo "FM1_NO_FETCH: $path ($url $commit) is missing" >&2; exit 1; }
            continue
        fi
        [ "$core" = fm1vst ] && [ -n "${FM1VST_SRC:-}" ] && [ -e "$dir/.git" ] && continue
        if [ ! -e "$dir/.git" ]; then
            mkdir -p "$dir"; git -C "$dir" init -q; git -C "$dir" remote add origin "$url"
        fi
        git -C "$dir" remote set-url origin "$url"     # (a pin that moved to another repository, e.g. a fork)
        [ "$(git -C "$dir" rev-parse -q --verify HEAD 2>/dev/null)" != "$commit" ] || continue
        echo "fetching $path ($url $commit)"
        GIT_LFS_SKIP_SMUDGE=1 git -C "$dir" fetch -q --depth 1 origin "$commit"
        GIT_LFS_SKIP_SMUDGE=1 git -C "$dir" checkout -q -f FETCH_HEAD
    done
done
