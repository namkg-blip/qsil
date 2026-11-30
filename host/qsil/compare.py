"""Back-to-back comparison of two runs of the same scenario.

Two tolerances are supported:
  tol  absolute difference (0 = bit-exact)
  ulp  distance in units in the last place, i.e. how many representable
       doubles lie between the two values (0 = bit-exact)
A value pair passes if it is within either tolerance that is set.
"""
from __future__ import annotations

import json
import math
import struct
from pathlib import Path

from .runner import read_trace


def _bits(x: float) -> bytes:
    return struct.pack("<d", x)


def ulp_distance(a: float, b: float) -> int:
    """Number of representable doubles between a and b (0 if bit-identical)."""
    ia = struct.unpack("<q", _bits(a))[0]
    ib = struct.unpack("<q", _bits(b))[0]
    # map the sign-magnitude ordering of IEEE doubles onto a monotonic integer line
    if ia < 0:
        ia = -(ia & 0x7FFFFFFFFFFFFFFF)
    if ib < 0:
        ib = -(ib & 0x7FFFFFFFFFFFFFFF)
    return abs(ia - ib)


def _same(a: float, b: float, tol: float, ulp: int) -> bool:
    if math.isnan(a) or math.isnan(b):
        # the link spells every NaN "nan", so NaN payloads are not compared
        return math.isnan(a) and math.isnan(b)
    if _bits(a) == _bits(b):
        return True
    if math.isinf(a) or math.isinf(b):
        # DBL_MAX and +inf are neighbouring bit patterns: an overflow is never "close"
        return False
    if tol > 0.0 and abs(a - b) <= tol:
        return True
    if ulp > 0 and ulp_distance(a, b) <= ulp:
        return True
    return False


def compare(run_a: Path, run_b: Path, tol: float = 0.0, ulp: int = 0) -> dict:
    ma = json.loads((run_a / "run.json").read_text(encoding="utf-8"))
    mb = json.loads((run_b / "run.json").read_text(encoding="utf-8"))
    ta, tb = read_trace(run_a / "trace.csv"), read_trace(run_b / "trace.csv")
    if ma["scenario"] != mb["scenario"]:
        raise ValueError("runs come from different scenarios")
    if ma["outputs"] != mb["outputs"] or ma["inputs"] != mb["inputs"]:
        raise ValueError(f"runs have different signals: A {ma['inputs']} -> {ma['outputs']}, "
                         f"B {mb['inputs']} -> {mb['outputs']}")
    if ma.get("dt") != mb.get("dt") or ma.get("faults") != mb.get("faults"):
        raise ValueError("runs used a different step size or different scenario faults")
    if not math.isfinite(tol) or tol < 0 or ulp < 0:
        raise ValueError("--tol must be a finite number >= 0 and --ulp >= 0")
    n = min(len(ta["k"]), len(tb["k"]))
    # same time axis, step by step
    if ta["k"][:n] != tb["k"][:n] or any(abs(x - y) > 1e-9 for x, y in zip(ta["t"][:n], tb["t"][:n])):
        raise ValueError("runs do not share the same steps and times")
    signals = []
    for name in ma["outputs"] + [s + "@seen" for s in ma["inputs"]]:
        if name not in tb:
            signals.append({"signal": name, "status": "missing in B"})
            continue
        a, b = ta[name][:n], tb[name][:n]
        first = next((i for i in range(n) if not _same(a[i], b[i], tol, ulp)), None)
        pairs = [(x, y) for x, y in zip(a, b) if not (math.isnan(x) or math.isnan(y))]
        # equal infinities differ by 0, not by inf - inf = NaN (keeps b2b.json valid JSON)
        diffs = [0.0 if x == y else abs(x - y) for x, y in pairs]
        ulps = [ulp_distance(x, y) for x, y in pairs]
        # NaN on one side only is a difference too (it has no ulp or abs size)
        nan_mismatch = sum(1 for x, y in zip(a, b) if math.isnan(x) != math.isnan(y))
        ndiff = sum(1 for x, y in pairs if _bits(x) != _bits(y)) + nan_mismatch
        signals.append({
            "signal": name,
            "status": "identical" if first is None else "diverges",
            # strict JSON has no Infinity: an infinite difference is written as a string
            "max_abs_diff": (lambda m: "inf" if math.isinf(m) else m)(max(diffs)) if diffs else 0.0,
            "max_ulp": max(ulps) if ulps else 0,
            "steps_not_bit_identical": ndiff,
            "nan_mismatch_steps": nan_mismatch,
            "first_step": first,
            "first_time": ta["t"][first] if first is not None else None,
            "a": a[first] if first is not None else None,
            "b": b[first] if first is not None else None,
        })
    ok = all(s["status"] == "identical" for s in signals) and len(ta["k"]) == len(tb["k"])
    return {
        "scenario": ma["scenario"],
        "a": {"dir": Path(run_a).as_posix(), "target": ma["target"], "verdict": ma["verdict"]},
        "b": {"dir": Path(run_b).as_posix(), "target": mb["target"], "verdict": mb["verdict"]},
        "tolerance": tol,
        "ulp": ulp,
        "steps": [len(ta["k"]), len(tb["k"])],
        "equivalent": ok,
        "signals": signals,
    }


def _g(x) -> str:
    return x if isinstance(x, str) else f"{x:.3g}"


def describe_tolerance(res: dict) -> str:
    parts = []
    if res.get("tolerance", 0):
        parts.append(f"abs {res['tolerance']:g}")
    if res.get("ulp", 0):
        parts.append(f"{res['ulp']} ulp")
    return "bit-exact" if not parts else " or ".join(parts)


def print_compare(res: dict) -> None:
    tag = "EQUIVALENT" if res["equivalent"] else "DIFFERENT"
    print(f"[{tag}] back-to-back '{res['scenario']}' ({describe_tolerance(res)})")
    if res["steps"][0] != res["steps"][1]:
        print(f"  ! runs have different lengths: {res['steps'][0]} vs {res['steps'][1]} steps")
    print(f"  A: {res['a']['target']}  ({res['a']['verdict']})")
    print(f"  B: {res['b']['target']}  ({res['b']['verdict']})")
    for s in res["signals"]:
        if s["status"] == "identical":
            if s.get("steps_not_bit_identical", 0) == 0:
                print(f"  = {s['signal']:<22} bit-identical")
            else:
                print(f"  ~ {s['signal']:<22} within tolerance ({s['steps_not_bit_identical']} steps differ, "
                      f"max {s['max_ulp']} ulp)")
        elif s["status"] == "diverges":
            print(f"  ! {s['signal']:<22} first differs at step {s['first_step']} "
                  f"(t={s['first_time']:.3f} s): {s['a']!r} vs {s['b']!r}; "
                  f"{s['steps_not_bit_identical']} steps differ, max {s['max_ulp']} ulp, max |diff| {_g(s['max_abs_diff'])}")
        else:
            print(f"  ? {s['signal']:<22} {s['status']}")
