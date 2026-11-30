"""qsil demo: one command from a checkout to an HTML report.

  qsil demo                       host only: build the host reference controllers and run the cruise suite
  qsil demo --key vm_key          also on QNX: build with qcc, deploy to the target, run the cruise suite
                                  on QNX against the host build, open the report

The QNX part needs the SDP environment (qcc on PATH) and a booted target that
accepts the ssh key for root (see "Running on QNX 8.0 (QEMU)" in the README).
"""
from __future__ import annotations

import datetime as _dt
import os
import shutil
import subprocess
import sys
import webbrowser
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


def _run(cmd: list[str]) -> None:
    print("$ " + " ".join(cmd), flush=True)
    subprocess.run(cmd, cwd=ROOT, check=True)


def cmd_demo(a) -> int:
    py = sys.executable
    if not (ROOT / "tools" / "build.py").exists():
        print(f"qsil demo needs the repository checkout ({ROOT} has no tools/build.py): "
              "install with 'pip install -e .' from the repository root")
        return 2
    stamp = _dt.datetime.now().strftime("%Y%m%d-%H%M%S")
    out = Path("runs") / f"demo-{stamp}"
    _run([py, "tools/build.py", "host"])
    env_path = os.pathsep.join([str(ROOT / "host"), os.environ.get("PYTHONPATH", "")])
    os.environ["PYTHONPATH"] = env_path
    if a.key:
        if not shutil.which("qcc"):
            print("qcc not found: load the QNX SDP environment first (qnxsdp-env.bat or qnxsdp-env.sh)")
            return 2
        _run([py, "tools/build.py", "qnx", "--arch", a.arch])
        _run([py, "tools/deploy.py", "--key", str(Path(a.key).resolve()), "--host", a.host, "--port", str(a.ssh_port),
              "--arch", a.arch, "--controller", "cruise"])
        target = f"qnx:{a.host}:{a.qsil_port}"
        suite = [py, "-m", "qsil", "suite", "--scenarios", "scenarios/cruise", "--target", target,
                 "--ref", "host:build/host/{controller}", "--port", str(a.port), "--emulated", "--out", str(out)]
        kind = "qnx"
    else:
        suite = [py, "-m", "qsil", "suite", "--scenarios", "scenarios/cruise", "--target",
                 "host:build/host/{controller}", "--port", str(a.port), "--out", str(out)]
        kind = "host"
    print("$ " + " ".join(suite), flush=True)
    rc = subprocess.run(suite, cwd=ROOT).returncode
    report = ROOT / out / "02_wheel_sensor_stuck" / kind / "report.html"
    if report.exists():
        print(f"\nreport: {report}")
        if not a.no_open:
            webbrowser.open(report.as_uri())
    return rc
