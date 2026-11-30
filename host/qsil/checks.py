"""Pass/fail evaluation of scenario checks against a recorded trace."""
from __future__ import annotations

import math


def _window(trace: dict, c: dict):
    t = trace["t"]
    t0 = float(c.get("from", 0.0))
    t1 = float(c.get("to", t[-1] + 1.0))
    return [i for i, ti in enumerate(t) if t0 - 1e-12 <= ti <= t1 + 1e-12]


def _col(trace: dict, name: str):
    if name not in trace:
        raise KeyError(f"check refers to unknown signal '{name}'. Known: {sorted(trace)}")
    return trace[name]


def percentile(values, q):
    v = sorted(values)
    if not v:
        return float("nan")
    i = min(len(v) - 1, max(0, int(math.ceil(q / 100.0 * len(v))) - 1))
    return v[i]


def evaluate(trace: dict, checks: list[dict], target_kind: str, emulated: bool = False) -> list[dict]:
    results = []
    for c in checks:
        r = {"id": c["id"], "name": c["name"], "type": c["type"]}
        kind = c["type"]
        only = c.get("targets")
        if only and target_kind not in only:
            r.update(status="skipped", detail=f"only evaluated on {', '.join(only)}")
            results.append(r)
            continue
        if kind == "track":
            idx = _window(trace, c)
            a, b = _col(trace, c["signal"]), _col(trace, c["ref"])
            diffs = [abs(a[i] - b[i]) for i in idx]
            # a NaN anywhere in the window fails the check (max() would skip it)
            err = math.nan if (not diffs or any(math.isnan(d) for d in diffs)) else max(diffs)
            ok = not math.isnan(err) and err <= float(c["tol"])
            r.update(status="pass" if ok else "fail", measured=err,
                     detail=f"max |{c['signal']} - {c['ref']}| = {err:.4g} (limit {c['tol']})")
        elif kind == "within":
            idx = _window(trace, c)
            a = _col(trace, c["signal"])
            vals = [a[i] for i in idx]
            lo, hi = float(c.get("lo", -math.inf)), float(c.get("hi", math.inf))
            nans = sum(1 for v in vals if not math.isfinite(v))  # NaN or infinite: never "within"
            finite = [v for v in vals if math.isfinite(v)]
            vmin, vmax = (min(finite), max(finite)) if finite else (math.nan, math.nan)
            ok = bool(vals) and nans == 0 and lo <= vmin and vmax <= hi
            r.update(status="pass" if ok else "fail", measured=[vmin, vmax],
                     detail=f"{c['signal']} in [{vmin:.4g}, {vmax:.4g}] (allowed [{lo:g}, {hi:g}])"
                     + (f", {nans} NaN or infinite samples" if nans else "") + ("" if vals else ", empty window"))
        elif kind == "reaches":
            t = trace["t"]
            a = _col(trace, c["signal"])
            after = float(c["after"])
            target = float(c["value"])
            op = c.get("op", ">=")
            hit = None
            for i, ti in enumerate(t):
                if ti + 1e-12 < after:
                    continue
                v = a[i]
                # an infinite output is not a value that reached the target
                if math.isfinite(v) and ((op == ">=" and v >= target) or (op == "<=" and v <= target)):
                    hit = ti - after
                    break
            limit = float(c["within"])
            ok = hit is not None and hit <= limit + 1e-12
            r.update(status="pass" if ok else "fail", measured=hit,
                     detail=(f"{c['signal']} {op} {target:g} {hit * 1000:.1f} ms after t={after:g} s"
                             if hit is not None else f"{c['signal']} never reached {target:g}")
                     + f" (limit {limit * 1000:.0f} ms)")
        elif kind == "exec_time":
            ex = [x / 1000.0 for x in _col(trace, "exec_ns")]
            limit = float(c["max_us"])
            # Real-time requirements are about the worst case; a percentile is
            # only used when the scenario asks for one explicitly.
            if "percentile" in c:
                q = float(c["percentile"])
                p, what = percentile(ex, q), f"p{q:g}"
            else:
                p, what = max(ex), "worst-case"
            ok = p <= limit
            detail = f"{what} controller step time {p:.1f} us (limit {limit:g} us)"
            if emulated:
                # an emulator's clock says nothing about real hardware
                r.update(status="info", measured=p,
                         detail=detail + "; emulated target, timing not judged")
            else:
                r.update(status="pass" if ok else "fail", measured=p, detail=detail)
        results.append(r)
    return results
