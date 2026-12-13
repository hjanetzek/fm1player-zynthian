#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Ronald Summers and contributors
# A stand-in for emcc / wasi-sdk's clang and clang++ (an fm1-base app's browser build calls one of them: fm1-base's
# tools/build.py --web "emcc", Mutable Dreams' tools/build_local.py web WASI_SDK/bin/clang[++]): object compiles go to the
# machine's compiler; the final link (-o app.wasm) becomes a shared module <id>.fm1core with the core shim
# (build_webcore.py).
import os, shlex, subprocess, sys
cxx_mode = os.path.basename(sys.argv[0]) in ("clang++", "emcc++", "em++")
cc = os.environ.get("CXX", "c++") if cxx_mode else os.environ.get("CC", "cc")
a = sys.argv[1:]
drop = ("--no-entry",)
a = [x for x in a if x not in drop and not (x.startswith("-s") and not x.startswith("-std") and x not in ("-shared", "-static"))
     and not x.startswith("-Wl,--no-entry") and not x.startswith("-Wl,--export-dynamic") and not x.startswith("-Wl,-z,stack")
     and not x.startswith("-Wl,--initial-memory") and not x.startswith("-Wl,--max-memory") and x != "-Wno-unknown-attributes"]
if "-c" in a:
    sys.exit(subprocess.call([cc, "-fPIC", "-fvisibility=default"] + a))
o = a.index("-o")
out_final = os.path.join(os.environ["FM1WEB_OUT"], os.path.basename(os.environ.get("FM1WEB_ID_FILE", "")) or "")
a[o + 1] = os.path.join(os.path.dirname(a[o + 1]), "app_native.so")   # (build.py's own output name, kept next to it)
defs = [d for d in os.environ["FM1WEB_DEFS"].split("|") if d]
cid = [d for d in defs if d.startswith("-DFM1WEB_ID=")][0].split('"')[1]
a[o + 1] = os.path.join(os.environ["FM1WEB_OUT"], cid + ".fm1core")
shim_o = a[o + 1] + ".shim.o"                    # the shim is C: compiled by the C compiler, whichever driver links
rc = subprocess.call([os.environ.get("CC", "cc"), "-c", "-O2", "-fPIC", "-fvisibility=hidden", "-I" + os.environ["FM1WEB_API"], os.environ["FM1WEB_SHIM"], "-o", shim_o] + defs)
if rc:
    sys.exit(rc)
# (LDFLAGS: the distribution's link flags, e.g. RELRO)
cmd = [cc, "-shared", "-fPIC", "-fvisibility=hidden"] + shlex.split(os.environ.get("LDFLAGS", "")) + a + [shim_o, "-lm", "-lpthread"]
sys.exit(subprocess.call(cmd))
