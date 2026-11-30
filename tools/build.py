#!/usr/bin/env python3
"""Build qsil for the host and/or QNX 8.0 without needing make.

  python tools/build.py host                 # host reference build with gcc/cc
  python tools/build.py qnx                  # qcc, x86_64 (QEMU)  -> build/qnx/x86_64
  python tools/build.py qnx --arch aarch64le # qcc, aarch64 (QEMU virt; Raspberry Pi 5 untested)

Two kinds of code are built differently on purpose:

* harness code (link, fault injection, bus, libqsil, host shim) is always
  compiled with -ffp-contract=off, so qsil itself computes the same bits on
  every target (see evidence/aarch64-fma-finding.md);
* controller code is the code under test. It is compiled with exactly the
  flags you give in --ctrl-cflags (default: none beyond -std=gnu11 -Wall -O2), so
  back-to-back compares the binaries built exactly that way.

For the QNX build, run qnxsdp-env.bat / source qnxsdp-env.sh first so that
qcc, QNX_HOST and QNX_TARGET are set.
"""
from __future__ import annotations

import argparse
import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
T = ROOT / "target"
INC = [f"-I{T / 'include'}", f"-I{T / 'common'}", f"-I{T / 'qnx'}"]
CONTROLLERS = {
    "cruise": [ROOT / "examples" / "cruise" / "cruise.c"],
    "thermal": [ROOT / "examples" / "thermal" / "thermal.c"],
}
HARNESS_FP = ["-ffp-contract=off"]
COMMON = ["-std=gnu11", "-Wall", "-O2"]


def run(cmd):
    print(" ".join(str(c) for c in cmd), flush=True)
    subprocess.run([str(c) for c in cmd], check=True)


def compile_objs(cc, pre, srcs, flags, objdir: Path, tag: str):
    objs = []
    for s in srcs:
        o = objdir / f"{Path(s).stem}.{tag}.o"
        run([cc, *pre, *COMMON, *flags, *INC, "-c", s, "-o", o])
        objs.append(o)
    return objs


def build_host(cc: str, ctrl_flags: list[str], suffix: str) -> None:
    out = ROOT / "build" / "host"
    objdir = out / "obj"
    objdir.mkdir(parents=True, exist_ok=True)
    libs = ["-lws2_32"] if os.name == "nt" else ["-lm"]
    exe = ".exe" if os.name == "nt" else ""
    harness = compile_objs(cc, [], [T / "host" / "qsil_host.c", T / "common" / "qsil_link.c"],
                           HARNESS_FP, objdir, "harness")
    for name, srcs in CONTROLLERS.items():
        # same warning and code-generation flags as the QNX build (only the compiler differs)
        ctrl = compile_objs(cc, [], srcs, ctrl_flags, objdir, f"ctrl{suffix}")
        run([cc, "-o", out / f"{name}{suffix}{exe}", *ctrl, *harness, *libs])


def build_qnx(arch: str, ctrl_flags: list[str], suffix: str) -> None:
    qcc = shutil.which("qcc")
    if not qcc:
        sys.exit("qcc not found: run qnxsdp-env.bat (Windows) or source qnxsdp-env.sh (Linux) first")
    out = ROOT / "build" / "qnx" / arch
    objdir = out / "obj"
    objdir.mkdir(parents=True, exist_ok=True)
    v = [f"-Vgcc_nto{arch}"]
    link = compile_objs(qcc, v, [T / "common" / "qsil_link.c"], HARNESS_FP, objdir, "harness")
    bus = compile_objs(qcc, v, [T / "qnx" / "qsil_bus.c"], HARNESS_FP, objdir, "harness")
    lib = compile_objs(qcc, v, [T / "qnx" / "qsil_qnx.c"], HARNESS_FP, objdir, "harness")
    run([qcc, *v, "-o", out / "qsil-bus", *bus, *link, "-lsocket", "-lm"])
    for name, srcs in CONTROLLERS.items():
        ctrl = compile_objs(qcc, v, srcs, ctrl_flags, objdir, f"ctrl{suffix}")
        run([qcc, *v, "-o", out / f"{name}{suffix}", *ctrl, *lib, "-lm"])
    # the target shell needs LF line endings even if git checked the file out with CRLF
    for name in ("qsil-serve.sh", "qsil-paced.sh"):
        script = (ROOT / "target" / "qnx" / name).read_bytes().replace(b"\r\n", b"\n")
        (out / name).write_bytes(script)
    print(f"built into {out}")


def main() -> None:
    p = argparse.ArgumentParser()
    p.add_argument("what", choices=["host", "qnx"])
    p.add_argument("--arch", default="x86_64", choices=["x86_64", "aarch64le"])
    p.add_argument("--cc", default=os.environ.get("CC", "gcc"))
    p.add_argument("--ctrl-cflags", "--cflags", dest="ctrl_cflags", default="",
                   help="flags for the controller under test, e.g. --ctrl-cflags=-DCRUISE_FLOAT")
    p.add_argument("--suffix", default="", help="append to controller names, e.g. _float")
    p.add_argument("--harness-allow-fma", action="store_true",
                   help="build the harness without -ffp-contract=off (reproduces evidence/aarch64-fma-finding.md)")
    a = p.parse_args()
    if a.harness_allow_fma:
        HARNESS_FP.clear()
    flags = a.ctrl_cflags.split()
    if a.what == "host":
        build_host(a.cc, flags, a.suffix)
    else:
        build_qnx(a.arch, flags, a.suffix)


if __name__ == "__main__":
    main()
