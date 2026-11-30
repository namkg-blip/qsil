"""Scenario files (TOML): driver inputs, plant events, faults and checks."""
from __future__ import annotations

import math

import tomllib
from dataclasses import dataclass, field
from pathlib import Path

FAULT_TYPES = {"stuck", "offset", "noise", "delay", "nan", "hold"}
CHECK_TYPES = {"track", "within", "reaches", "exec_time"}
CHECK_KEYS = {"track": ("signal", "ref", "tol"), "within": ("signal",),
              "reaches": ("signal", "value", "after", "within"), "exec_time": ("max_us",)}
# every key a check or fault may carry: a misspelt key must not be ignored silently
_COMMON = {"type", "id", "name"}
CHECK_ALLOWED = {"track": _COMMON | {"signal", "ref", "tol", "from", "to"},
                 "within": _COMMON | {"signal", "lo", "hi", "from", "to"},
                 "reaches": _COMMON | {"signal", "value", "after", "within", "op"},
                 "exec_time": _COMMON | {"max_us", "percentile", "targets"}}
FAULT_ALLOWED = {"signal", "type", "start", "end", "value"}


@dataclass
class Scenario:
    path: Path
    name: str
    controller: str
    description: str
    requirement: str
    dt: float
    duration: float
    plant_model: str
    plant_params: dict
    drive: list[dict]
    events: list[dict]
    faults: list[dict]
    checks: list[dict]
    raw: dict = field(repr=False, default_factory=dict)

    @property
    def dt_ns(self) -> int:
        return int(round(self.dt * 1e9))

    @property
    def steps(self) -> int:
        return int(round(self.duration / self.dt))

    def drive_at(self, t: float) -> dict:
        """Piecewise-constant driver inputs: the last row with row.t <= t wins per signal."""
        cur: dict = {}
        for row in self.drive:
            if row["t"] <= t + 1e-12:
                cur.update({k: float(v) for k, v in row.items() if k != "t"})
        return cur


def load(path: str | Path) -> Scenario:
    path = Path(path)
    with open(path, "rb") as fh:
        d = tomllib.load(fh)
    s = d.get("scenario", {})
    plant = d.get("plant", {})
    sc = Scenario(
        path=path,
        name=s.get("name", path.stem),
        controller=s.get("controller", ""),
        description=s.get("description", ""),
        requirement=s.get("requirement", ""),
        dt=float(s.get("dt", 0.001)),
        duration=float(s["duration"]),
        plant_model=plant.get("model", "vehicle"),
        plant_params=dict(plant.get("params", {})),
        drive=sorted(d.get("drive", []), key=lambda r: r["t"]),
        events=sorted(d.get("event", []), key=lambda r: r["t"]),
        faults=list(d.get("fault", [])),
        checks=list(d.get("check", [])),
        raw=d,
    )
    _validate(sc)
    return sc


def _validate(sc: Scenario) -> None:
    if not (math.isfinite(sc.dt) and math.isfinite(sc.duration)) or sc.dt <= 0 or sc.duration <= 0:
        raise ValueError(f"{sc.path}: dt and duration must be positive numbers")
    if sc.dt_ns < 1:
        raise ValueError(f"{sc.path}: dt is shorter than 1 ns")
    if sc.steps < 1:
        raise ValueError(f"{sc.path}: duration is shorter than one step")
    for f in sc.faults:
        if f.get("type") not in FAULT_TYPES:
            raise ValueError(f"{sc.path}: unknown fault type {f.get('type')!r}")
        if "signal" not in f or "start" not in f:
            raise ValueError(f"{sc.path}: fault needs signal and start")
        extra = sorted(set(f) - FAULT_ALLOWED)
        if extra:
            raise ValueError(f"{sc.path}: fault on {f['signal']} has unknown keys {extra}")
        if not all(math.isfinite(float(f[k])) for k in ("start", "end") if k in f) \
                or f["start"] < 0 or f.get("end", f["start"]) < f["start"]:
            raise ValueError(f"{sc.path}: fault on {f['signal']}: start must be >= 0 and end >= start")
    for i, c in enumerate(sc.checks):
        if c.get("type") not in CHECK_TYPES:
            raise ValueError(f"{sc.path}: check {i} has unknown type {c.get('type')!r}")
        missing = [k for k in CHECK_KEYS[c["type"]] if k not in c]
        if missing:
            raise ValueError(f"{sc.path}: check {i} ({c['type']}) is missing {', '.join(missing)}")
        extra = sorted(set(c) - CHECK_ALLOWED[c["type"]])
        if extra:
            raise ValueError(f"{sc.path}: check {i} ({c['type']}) has unknown keys {extra}")
        if c["type"] == "within" and "lo" not in c and "hi" not in c:
            raise ValueError(f"{sc.path}: check {i} (within) needs lo, hi or both")
        if c["type"] == "reaches" and c.get("op", ">=") not in (">=", "<="):
            raise ValueError(f"{sc.path}: check {i}: op must be '>=' or '<=', not {c.get('op')!r}")
        c.setdefault("id", f"C{i + 1}")
        c.setdefault("name", c["id"])
