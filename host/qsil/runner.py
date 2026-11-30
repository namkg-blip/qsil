"""Closed-loop lockstep run: plant on the host, controller on a target."""
from __future__ import annotations

import csv
import datetime as _dt
import json
import math
import os
import platform
import subprocess
import time
from dataclasses import dataclass
from pathlib import Path

from . import checks as _checks
from .plants import load_plant
from .protocol import Link
from .scenario import Scenario



def json_safe(o):
    """Strict JSON (RFC 8259) has no NaN or Infinity: write those as "nan", "inf", "-inf"."""
    if isinstance(o, float) and not math.isfinite(o):
        return "nan" if math.isnan(o) else ("inf" if o > 0 else "-inf")
    if isinstance(o, dict):
        return {k: json_safe(v) for k, v in o.items()}
    if isinstance(o, (list, tuple)):
        return [json_safe(v) for v in o]
    return o


def dump_json(path: Path, obj) -> None:
    path.write_text(json.dumps(json_safe(obj), indent=2, allow_nan=False), encoding="utf-8")

@dataclass
class Target:
    """Where the controller runs.

    host:<exe>          spawn a host reference build and connect on localhost
    qnx:<addr>:<port>   connect to qsil-bus on a QNX 8.0 target (QEMU or board)
    """
    kind: str
    exe: str | None = None
    addr: str = "127.0.0.1"
    port: int = 7700

    @staticmethod
    def parse(spec: str, port: int = 7700) -> "Target":
        kind, _, rest = spec.partition(":")
        if kind == "host":
            return Target("host", exe=rest, port=port)
        if kind == "qnx":
            addr, _, p = rest.rpartition(":") if rest.count(":") else (rest, "", "")
            return Target("qnx", addr=addr or "127.0.0.1", port=int(p) if p else port)
        raise ValueError(f"unknown target '{spec}' (use host:<exe> or qnx:<addr>[:port])")

    def label(self) -> str:
        return f"host ({Path(self.exe).name})" if self.kind == "host" else f"qsil-bus @ {self.addr}:{self.port}"


def host_exe(spec: str, controller: str) -> Path:
    """Resolve a host build path; '.exe' may be given or left out on any OS."""
    p = Path(spec.replace("{controller}", controller))
    if not p.exists():
        alt = p.with_suffix("") if p.suffix == ".exe" else p.with_name(p.name + ".exe")
        if alt.exists():
            p = alt
    if not p.exists():
        raise FileNotFoundError(f"host build not found: {p} (run: python tools/build.py host)")
    return p.resolve()


def run(sc: Scenario, target: Target, out_dir: Path, quiet: bool = False, emulated: bool = False) -> dict:
    out_dir.mkdir(parents=True, exist_ok=True)
    proc = None
    log = None
    plant = load_plant(sc.plant_model)(**sc.plant_params)  # fail before starting a controller
    try:
        if target.kind == "host":
            env = dict(os.environ, QSIL_PORT=str(target.port))
            exe = host_exe(target.exe, sc.controller or "cruise")
            log = open(out_dir / "controller.log", "w", encoding="utf-8")
            proc = subprocess.Popen([str(exe)], env=env, stdout=log, stderr=subprocess.STDOUT)
        return _run(sc, target, out_dir, quiet, emulated, proc, plant)
    finally:
        if proc is not None and proc.poll() is None:
            try:
                proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
        if log is not None:
            log.close()


def _columns(link, plant) -> list[str]:
    return (["k", "t"] + [x for n in link.inputs for x in (n, n + "@seen")] + list(link.outputs)
            + list(plant.states()) + ["exec_ns"])


def _preflight(sc: Scenario, plant):
    """Checks that need the controller's signals; run inside the handshake, before START."""
    def check(link):
        if sc.controller and link.name != sc.controller:
            raise RuntimeError(f"scenario expects controller '{sc.controller}' but the target runs '{link.name}'"
                               f" (deploy the right controller, e.g. tools/deploy.py --controller {sc.controller})")
        names = _columns(link, plant)
        clash = sorted({n for n in names if names.count(n) > 1})
        if clash:
            raise ValueError(f"signal names used twice (controller inputs, outputs, plant states): {clash}")
        # a [[drive]] key that is not a controller input would be ignored silently
        stray = sorted({k for row in sc.drive for k in row if k != "t"} - set(link.inputs))
        if stray:
            raise ValueError(f"{sc.path}: [[drive]] sets {stray}, which are not inputs of '{link.name}' {link.inputs}")
        # a misspelt signal in a check should fail now, not after a full run
        unknown = sorted({c[k] for c in sc.checks for k in ("signal", "ref") if k in c} - set(names))
        if unknown:
            raise ValueError(f"{sc.path}: checks refer to unknown signals {unknown}; known: {sorted(names)}")
    return check


def _run(sc: Scenario, target: Target, out_dir: Path, quiet: bool, emulated: bool, proc, plant) -> dict:
    link = Link(target.addr, target.port, proc=proc)
    try:
        link.handshake(sc.dt_ns, sc.faults, check=_preflight(sc, plant))
    except BaseException:
        link.sock.close()
        if proc is not None:
            proc.kill()
        raise
    cols: dict[str, list] = {n: [] for n in _columns(link, plant)}

    try:
        return _loop(sc, target, out_dir, quiet, emulated, plant, link, cols)
    finally:
        link.sock.close()  # also on an error mid-run, so a host controller is not left waiting


def _loop(sc, target, out_dir, quiet, emulated, plant, link, cols) -> dict:
    events = list(sc.events)
    wall0 = time.perf_counter()
    for k in range(sc.steps):
        t_ns = k * sc.dt_ns
        t = t_ns * 1e-9
        while events and events[0]["t"] <= t + 1e-12:
            ev = events.pop(0)
            for name, val in ev.items():
                if name != "t":
                    plant.event(name, val)
        avail = dict(sc.drive_at(t))
        avail.update(plant.sensors(t))
        missing = [n for n in link.inputs if n not in avail]
        if missing:
            raise RuntimeError(f"no source for controller inputs {missing}: add them to [[drive]]")
        values = [avail[n] for n in link.inputs]
        outs, seen, exec_ns = link.step(k, t_ns, values)
        outd = dict(zip(link.outputs, outs))

        cols["k"].append(k)
        cols["t"].append(t)
        for n, v, s in zip(link.inputs, values, seen):
            cols[n].append(v)
            cols[n + "@seen"].append(s)
        for n, v in outd.items():
            cols[n].append(v)
        for n, v in plant.states().items():
            cols[n].append(v)
        cols["exec_ns"].append(exec_ns)

        plant.advance(outd, sc.dt)
    wall = time.perf_counter() - wall0
    link.end()

    write_trace(out_dir / "trace.csv", cols)  # keep the trace even if a check cannot be evaluated
    results = _checks.evaluate(cols, sc.checks, target.kind, emulated)
    ex = cols["exec_ns"]
    meta = {
        "scenario": sc.name,
        "scenario_file": Path(sc.path).as_posix(),
        "requirement": sc.requirement,
        "description": sc.description,
        "target": f"{link.target} ({target.label().replace('{controller}', sc.controller or 'cruise')})",
        "target_os": link.target,
        "emulated": emulated,
        "target_kind": target.kind,
        "controller": link.name,
        "inputs": link.inputs,
        "outputs": link.outputs,
        "dt": sc.dt,
        "steps": sc.steps,
        "faults": sc.faults,
        "checks": results,
        "verdict": "fail" if any(r["status"] == "fail" for r in results) else "pass",
        "exec_us": {
            "min": min(ex) / 1000.0, "median": _checks.percentile(ex, 50) / 1000.0,
            "p99": _checks.percentile(ex, 99) / 1000.0, "p999": _checks.percentile(ex, 99.9) / 1000.0,
            "max": max(ex) / 1000.0,
        },
        "wall_seconds": wall,
        "steps_per_second": sc.steps / wall if wall > 0 else None,
        "host": f"{platform.system()} {platform.release()} / Python {platform.python_version()}",
        "finished": _dt.datetime.now().isoformat(timespec="seconds"),
    }
    dump_json(out_dir / "run.json", meta)
    if not quiet:
        print(f"[{meta['verdict'].upper()}] {sc.name} on {meta['target']}: "
              f"{sc.steps} steps in {wall:.2f} s, controller p99.9 {meta['exec_us']['p999']:.1f} us")
        for r in results:
            print(f"  {r['id']:<4} {r['status']:<7} {r['name']}: {r.get('detail', '')}")
    return meta


def write_trace(path: Path, cols: dict) -> None:
    names = list(cols)
    with open(path, "w", newline="", encoding="utf-8") as fh:
        w = csv.writer(fh)
        w.writerow(names)
        for row in zip(*(cols[n] for n in names)):
            w.writerow([x.hex() if isinstance(x, float) else x for x in row])


def read_trace(path: Path) -> dict:
    with open(path, newline="", encoding="utf-8") as fh:
        r = csv.reader(fh)
        names = next(r)
        cols = {n: [] for n in names}
        for row in r:
            for n, v in zip(names, row):
                cols[n].append(_parse(v))
    return cols


def _parse(v: str):
    if v.startswith(("0x", "-0x")) or v in ("nan", "inf", "-inf"):
        return float.fromhex(v) if "x" in v else float(v)
    try:
        return int(v)
    except ValueError:
        return float(v)
