"""qsil command line.

  qsil run      --scenario S.toml --target host:build/host/cruise.exe [--out runs/x]
  qsil run      --scenario S.toml --target qnx:127.0.0.1:7700
  qsil compare  RUN_A RUN_B [--tol 0] [--ulp 0]   writes b2b.json and report.html into RUN_B
  qsil suite    --scenarios DIR --target ... [--ref host:exe]
  qsil report   RUN [--compare RUN_B]
  qsil demo     [--key vm_key]   one command: build, deploy, run the cruise suite, open the report
  qsil paced    --key vm_key [--host H --ssh-port 2222 --controller cruise --period 2000 --steps 5000]
"""
from __future__ import annotations

import argparse
import datetime as _dt
import json
import math
import subprocess
import sys
from pathlib import Path

from . import compare as _compare
from . import demo as _demo
from . import paced as _paced
from . import report as _report
from . import runner as _runner
from . import scenario as _scenario


def _default_out(sc, target) -> Path:
    stamp = _dt.datetime.now().strftime("%Y%m%d-%H%M%S")
    return Path("runs") / f"{stamp}-{sc.path.stem}-{target.kind}"


def cmd_run(a) -> int:
    sc = _scenario.load(a.scenario)
    tgt = _runner.Target.parse(a.target, a.port)
    out = Path(a.out) if a.out else _default_out(sc, tgt)
    meta = _runner.run(sc, tgt, out, emulated=a.emulated)
    rep = _report.build(out)
    print(f"  report: {rep}")
    return 0 if meta["verdict"] == "pass" else 1


def cmd_compare(a) -> int:
    res = _compare.compare(Path(a.run_a), Path(a.run_b), a.tol, a.ulp)
    _compare.print_compare(res)
    _runner.dump_json(Path(a.run_b, "b2b.json"), res)
    _report.build(Path(a.run_b), res)
    return 0 if res["equivalent"] else 1


def cmd_suite(a) -> int:
    if a.ref and (not math.isfinite(a.tol) or a.tol < 0 or a.ulp < 0):
        raise ValueError("--tol must be a finite number >= 0 and --ulp >= 0")
    files = sorted(Path(a.scenarios).glob("*.toml"))
    if not files:
        print(f"no scenario files (*.toml) in {a.scenarios}", file=sys.stderr)
        return 2
    tgt = _runner.Target.parse(a.target, a.port)
    ref = _runner.Target.parse(a.ref, a.port + 1) if a.ref else None
    stamp = _dt.datetime.now().strftime("%Y%m%d-%H%M%S")
    root = Path(a.out or f"runs/suite-{stamp}")
    rows = []
    for f in files:
        sc = _scenario.load(f)
        d = root / f.stem
        m = _runner.run(sc, tgt, d / tgt.kind, emulated=a.emulated)
        row = {"scenario": sc.name, "file": f.name, "verdict": m["verdict"],
               "p999_us": m["exec_us"]["p999"], "report": (d / tgt.kind / "report.html").as_posix()}
        res = None
        if ref:
            _runner.run(sc, ref, d / "ref", quiet=True, emulated=a.emulated and ref.kind == "qnx")
            res = _compare.compare(d / "ref", d / tgt.kind, a.tol, a.ulp)
            _compare.print_compare(res)
            _runner.dump_json(d / tgt.kind / "b2b.json", res)
            row["b2b"] = "equivalent" if res["equivalent"] else "different"
        _report.build(d / tgt.kind, res)
        rows.append(row)
    _runner.dump_json(root / "suite.json", rows)
    print("\nSUITE SUMMARY")
    for r in rows:
        extra = f"  b2b {r['b2b']}" if "b2b" in r else ""
        print(f"  {r['verdict'].upper():<5} {r['scenario']}{extra}")
    bad = [r for r in rows if r["verdict"] != "pass" or r.get("b2b") == "different"]
    return 1 if bad else 0


def cmd_report(a) -> int:
    res = None
    if a.compare:
        res = _compare.compare(Path(a.compare), Path(a.run), a.tol, a.ulp)
    print(_report.build(Path(a.run), res))
    return 0


def main(argv=None) -> int:
    p = argparse.ArgumentParser(prog="qsil", description="Lockstep target-in-the-loop harness for QNX 8.0")
    sub = p.add_subparsers(dest="cmd", required=True)

    r = sub.add_parser("run", help="run one scenario closed-loop")
    r.add_argument("--scenario", required=True)
    r.add_argument("--target", required=True, help="host:<exe> or qnx:<addr>[:port]")
    r.add_argument("--port", type=int, default=7700)
    r.add_argument("--out")
    r.add_argument("--emulated", action="store_true", help="target runs in an emulator: report timing checks as info only")
    r.set_defaults(fn=cmd_run)

    c = sub.add_parser("compare", help="back-to-back compare two runs")
    c.add_argument("run_a")
    c.add_argument("run_b")
    c.add_argument("--tol", type=float, default=0.0, help="absolute tolerance (0 = bit-exact)")
    c.add_argument("--ulp", type=int, default=0, help="tolerance in units in the last place (0 = bit-exact)")
    c.set_defaults(fn=cmd_compare)

    s = sub.add_parser("suite", help="run every scenario in a folder")
    s.add_argument("--scenarios", required=True)
    s.add_argument("--target", required=True)
    s.add_argument("--ref", help="reference target for back-to-back, e.g. host:<exe>")
    s.add_argument("--port", type=int, default=7700, help="port of the target; a host reference build (--ref) uses the next one")
    s.add_argument("--out")
    s.add_argument("--emulated", action="store_true", help="target runs in an emulator: report timing checks as info only")
    s.add_argument("--tol", type=float, default=0.0, help="back-to-back absolute tolerance")
    s.add_argument("--ulp", type=int, default=0, help="back-to-back tolerance in ulp")
    s.set_defaults(fn=cmd_suite)

    g = sub.add_parser("report", help="rebuild the HTML report of a run")
    g.add_argument("run")
    g.add_argument("--compare")
    g.add_argument("--tol", type=float, default=0.0)
    g.add_argument("--ulp", type=int, default=0)
    g.set_defaults(fn=cmd_report)

    q = sub.add_parser("paced", help="timer-paced runs on a QNX target (priorities, load, deadline misses)")
    q.add_argument("--host", default="127.0.0.1")
    q.add_argument("--ssh-port", type=int, default=2222)
    q.add_argument("--key", required=True, help="ssh key for root on the target")
    q.add_argument("--dir", default="/tmp/qsil", help="where tools/deploy.py put the build")
    q.add_argument("--controller", default="cruise")
    q.add_argument("--period", type=int, default=2000, help="period in microseconds")
    q.add_argument("--steps", type=int, default=5000)
    q.add_argument("--max-miss", type=float, default=1.0, help="deadline check: misses at most this percent")
    q.add_argument("--out")
    q.set_defaults(fn=_paced.cmd_paced)

    d = sub.add_parser("demo", help="one command: build, (deploy,) run the cruise suite, open the report")
    d.add_argument("--key", help="ssh key for root on a QNX target; without it the demo runs on the host only")
    d.add_argument("--host", default="127.0.0.1")
    d.add_argument("--ssh-port", type=int, default=2222)
    d.add_argument("--qsil-port", type=int, default=7700, help="port on this PC that reaches the bus")
    d.add_argument("--arch", default="x86_64", choices=["x86_64", "aarch64le"])
    d.add_argument("--port", type=int, default=7790, help="local port for the host build (with --key: for the reference, which uses the next one)")
    d.add_argument("--no-open", action="store_true", help="do not open the report in a browser")
    d.set_defaults(fn=_demo.cmd_demo)

    a = p.parse_args(argv)
    try:
        return a.fn(a)
    except (ValueError, KeyError, OSError, RuntimeError, subprocess.CalledProcessError) as e:
        # bad input or an unreachable target: a message, not a traceback (ProtocolError is a RuntimeError; socket timeouts and resets are OSError)
        msg = e.args[0] if isinstance(e, KeyError) and e.args else e
        print(f"qsil {a.cmd}: {msg}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
