#!/usr/bin/env python3
"""Copy the QNX build to a target and start qsil-serve there.

  python tools/deploy.py --key vm_key                      # QEMU with port 2222 forwarded
  python tools/deploy.py --host 192.168.1.50 --port 22 --key ~/.ssh/id_ed25519 --arch aarch64le

The target must run sshd and accept the key for root (mkqnximage --root=yes
--ssh-ident=<key>.pub does that). qsil-bus attaches a path in the QNX path
space, which needs root.
"""
from __future__ import annotations

import argparse
import shlex
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
# Windows' bundled OpenSSH can fail with "Corrupted MAC on input" against
# QEMU user networking with the default cipher; these are safe everywhere.
CRYPTO = ["-c", "aes128-ctr", "-o", "MACs=hmac-sha2-256"]


def main() -> int:
    p = argparse.ArgumentParser()
    p.add_argument("--host", default="127.0.0.1")
    p.add_argument("--port", type=int, default=2222)
    p.add_argument("--key", required=True)
    p.add_argument("--arch", default="x86_64", choices=["x86_64", "aarch64le"])
    p.add_argument("--controller", default="cruise")
    p.add_argument("--dir", default="/tmp/qsil")
    p.add_argument("--qsil-port", type=int, default=7700)
    a = p.parse_args()
    # these go into remote shell commands
    def plain(s: str, extra: str) -> bool:
        return s != "" and all(ch.isascii() and (ch.isalnum() or ch in extra) for ch in s)

    if not plain(a.controller, "_-") or a.controller.startswith(("qsil", "-")):
        sys.exit("--controller must be a plain name (letters, digits, _ and -) that does not start with 'qsil'")
    if not a.dir.startswith("/") or not plain(a.dir, "/_-.") or ".." in a.dir.split("/"):
        sys.exit("--dir must be an absolute path of letters, digits, /, _, - and .")

    build = ROOT / "build" / "qnx" / a.arch
    files = [build / "qsil-bus", build / "qsil-serve.sh", build / "qsil-paced.sh", build / a.controller]
    missing = [f for f in files if not f.exists()]
    if missing:
        sys.exit(f"missing {missing}: run 'python tools/build.py qnx --arch {a.arch}' first")
    common = ["-i", a.key, "-o", "StrictHostKeyChecking=accept-new", "-o", "BatchMode=yes", *CRYPTO]
    dest = f"root@{a.host}"

    def ssh(cmd: str) -> None:
        subprocess.run(["ssh", *common, "-p", str(a.port), dest, cmd], check=True)

    # stop a previous deployment: running binaries cannot be overwritten
    ctrl = " ".join(f.name for f in files if f.name.startswith(a.controller))
    d = shlex.quote(a.dir)
    ssh(f"mkdir -p {d}; "
        # every shell running qsil-serve.sh, whatever version deployed it
        f"for p in $(pidin -f aA | grep '[q]sil-serve' | awk '{{print $1}}'); do kill $p; done; "
        f"slay -f qsil-bus {ctrl} >/dev/null 2>&1; rm -f {d}/serve.pid {d}/bus.pid; sleep 1; true")
    subprocess.run(["scp", *common, "-P", str(a.port), *map(str, files), f"{dest}:{a.dir}/"], check=True)
    ssh(f"chmod +x {d}/*; nohup {d}/qsil-serve.sh {a.controller} {a.qsil_port} "
        f"> {d}/serve.log 2>&1 & sleep 2; cat {d}/serve.log; echo; cat /dev/qsil")
    print(f"\nready. The bus listens on port {a.qsil_port} inside the target; with QEMU port forwarding use "
          f"the port on your PC that forwards to it (tools/run-qemu.ps1 -QsilPort, 7700 for the first VM):\n"
          f"  python -m qsil run --scenario <file> --target qnx:{a.host}:<forwarded port> --emulated   (PYTHONPATH=host)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
