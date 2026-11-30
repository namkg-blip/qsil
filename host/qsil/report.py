"""Self-contained HTML report (inline SVG, no external assets)."""
from __future__ import annotations

import html
import json
import math
import sys
from pathlib import Path

from .compare import _g
from .runner import read_trace

PALETTE = ["#2563eb", "#d97706", "#059669", "#dc2626", "#7c3aed", "#0891b2"]

CSS = """
body{font:14px/1.45 system-ui,Segoe UI,Arial,sans-serif;margin:0;background:#f8fafc;color:#0f172a}
main{max-width:1060px;margin:0 auto;padding:24px 16px 48px}
h1{font-size:22px;margin:0 0 4px} h2{font-size:17px;margin:28px 0 8px}
.meta{color:#475569;margin:0 0 16px}
.badge{display:inline-block;padding:2px 10px;border-radius:12px;font-weight:600;color:#fff}
.pass{background:#059669}.fail{background:#dc2626}.skipped{background:#64748b}.info{background:#2563eb}
table{border-collapse:collapse;width:100%;background:#fff}
td,th{border:1px solid #e2e8f0;padding:6px 8px;text-align:left;vertical-align:top}
th{background:#f1f5f9}
.card{background:#fff;border:1px solid #e2e8f0;border-radius:8px;padding:12px;margin:10px 0}
.legend span{margin-right:14px;white-space:nowrap}
.legend i{display:inline-block;width:14px;height:3px;margin-right:5px;vertical-align:middle}
svg text{font:11px system-ui,Segoe UI,Arial,sans-serif;fill:#475569}
code{background:#f1f5f9;padding:1px 4px;border-radius:4px}
"""


def _nice_ticks(lo, hi, n=5):
    if hi <= lo:
        hi = lo + 1.0
    span = hi - lo
    step = 10 ** math.floor(math.log10(span / n))
    for m in (1, 2, 2.5, 5, 10):
        if span / (step * m) <= n:
            step *= m
            break
    start = math.floor(lo / step) * step
    ticks = []
    v = start
    while v <= hi + step * 0.5:
        ticks.append(round(v, 10))
        v += step
    return ticks


def _plot(trace, signals, title, bands, width=1000, height=220):
    t = trace["t"]
    n = len(t)
    stride = max(1, n // 1500)
    idx = list(range(0, n, stride))
    # NaN and infinite samples have no place on the axis: they break the line instead
    vals = [trace[s][i] for s in signals for i in idx if math.isfinite(trace[s][i])]
    lo, hi = (min(vals), max(vals)) if vals else (0.0, 1.0)
    pad = (hi - lo) * 0.08 or 0.5
    ticks = _nice_ticks(lo - pad, hi + pad)
    ylo, yhi = ticks[0], ticks[-1]
    L, R, T, B = 56, 12, 22, 26
    pw, ph = width - L - R, height - T - B
    t0, t1 = t[0], t[-1] if t[-1] > t[0] else t[0] + 1

    def X(x):
        return L + (x - t0) / (t1 - t0) * pw

    def Y(y):
        return T + (1 - (y - ylo) / (yhi - ylo)) * ph

    out = [f'<svg viewBox="0 0 {width} {height}" width="100%" role="img" aria-label="{html.escape(title)}">',
           f'<text x="{L}" y="14" style="font-weight:600;fill:#0f172a">{html.escape(title)}</text>']
    for b0, b1, label in bands:
        x0, x1 = X(max(b0, t0)), X(min(b1, t1))
        if x1 > x0:
            out.append(f'<rect x="{x0:.1f}" y="{T}" width="{x1 - x0:.1f}" height="{ph}" fill="#fee2e2"/>')
            out.append(f'<text x="{x0 + 3:.1f}" y="{T + 12}" style="fill:#b91c1c">{html.escape(label)}</text>')
    for v in ticks:
        out.append(f'<line x1="{L}" x2="{L + pw}" y1="{Y(v):.1f}" y2="{Y(v):.1f}" stroke="#e2e8f0"/>')
        out.append(f'<text x="{L - 6}" y="{Y(v) + 4:.1f}" text-anchor="end">{v:g}</text>')
    for v in _nice_ticks(t0, t1, 10):
        if t0 <= v <= t1:
            out.append(f'<text x="{X(v):.1f}" y="{height - 8}" text-anchor="middle">{v:g} s</text>')
    out.append(f'<rect x="{L}" y="{T}" width="{pw}" height="{ph}" fill="none" stroke="#cbd5e1"/>')
    for j, s in enumerate(signals):
        pts = []
        segs = []
        for i in idx:
            y = trace[s][i]
            if not math.isfinite(y):
                if pts:
                    segs.append(pts)
                pts = []
                continue
            pts.append(f"{X(t[i]):.1f},{Y(y):.1f}")
        if pts:
            segs.append(pts)
        for p in segs:
            out.append(f'<polyline fill="none" stroke="{PALETTE[j % len(PALETTE)]}" '
                       f'stroke-width="1.6" points="{" ".join(p)}"/>')
    out.append("</svg>")
    legend = "".join(f'<span><i style="background:{PALETTE[j % len(PALETTE)]}"></i>{html.escape(s)}</span>'
                     for j, s in enumerate(signals))
    return f'<div class="card">{"".join(out)}<div class="legend">{legend}</div></div>'


def _hist(values_us, width=1000, height=180):
    v = sorted(values_us)
    if not v:
        return ""
    hi = v[min(len(v) - 1, int(len(v) * 0.999))] * 1.2 or 1.0
    nb = 60
    bins = [0] * nb
    over = 0
    for x in v:
        b = int(x / hi * nb)
        if b >= nb:
            over += 1
        else:
            bins[b] += 1
    peak = max(bins) or 1
    L, B, T = 56, 26, 14
    pw, ph = width - L - 12, height - B - T
    bw = pw / nb
    out = [f'<svg viewBox="0 0 {width} {height}" width="100%" role="img" aria-label="step time histogram">']
    for i, c in enumerate(bins):
        if c:
            h = math.log1p(c) / math.log1p(peak) * ph
            out.append(f'<rect x="{L + i * bw:.1f}" y="{T + ph - h:.1f}" width="{bw - 1:.1f}" '
                       f'height="{h:.1f}" fill="#2563eb"/>')
    for v_ in _nice_ticks(0, hi, 8):
        if v_ <= hi:
            out.append(f'<text x="{L + v_ / hi * pw:.1f}" y="{height - 8}" text-anchor="middle">{v_:g} us</text>')
    out.append(f'<text x="{L}" y="10">count (log scale); {over} samples beyond axis</text>')
    out.append("</svg>")
    return f'<div class="card">{"".join(out)}</div>'


def _override_intervals(trace, inputs):
    out = []
    t = trace["t"]
    for sig in inputs:
        sent, seen = trace.get(sig), trace.get(sig + "@seen")
        if sent is None or seen is None:
            continue
        start = None
        for i in range(len(t)):
            a, b = sent[i], seen[i]
            differs = not (a == b or (math.isnan(a) and math.isnan(b)))
            if differs and start is None:
                start = t[i]
            elif not differs and start is not None:
                out.append((sig, start, t[i]))
                start = None
        if start is not None:
            out.append((sig, start, t[-1]))
    return out


def build(run_dir: Path, compare_result: dict | None = None, out: Path | None = None) -> Path:
    meta = json.loads((run_dir / "run.json").read_text(encoding="utf-8"))
    trace = read_trace(run_dir / "trace.csv")
    sc_plots = []
    try:
        import tomllib
        with open(meta["scenario_file"], "rb") as fh:
            sc_plots = tomllib.load(fh).get("plot", [])
    except OSError:
        print(f"report: scenario file {meta['scenario_file']} not found, plotting outputs only", file=sys.stderr)
    if not sc_plots:
        sc_plots = [{"title": o, "signals": [o]} for o in meta["outputs"]]

    bands = [(f["start"], f.get("end", 1e9), f"{f['type']} fault on {f['signal']}") for f in meta["faults"]]
    # Inputs the controller saw differently from what the runner sent, whatever
    # the cause: scenario faults or faults injected live through /dev/qsil.
    overrides = _override_intervals(trace, meta["inputs"])
    for sig, t0, t1 in overrides:
        # the parts of an altered interval that no scenario fault on that signal covers
        pieces = [(t0, t1)]
        for a, b in sorted((f["start"], f.get("end", 1e9)) for f in meta["faults"] if f["signal"] == sig):
            nxt = []
            for p0, p1 in pieces:
                if b <= p0 or a >= p1:
                    nxt.append((p0, p1))
                    continue
                if p0 < a:
                    nxt.append((p0, a))
                if b < p1:
                    nxt.append((b, p1))
            pieces = nxt
        for p0, p1 in pieces:
            if p1 - p0 > 1e-9:
                bands.append((p0, p1, f"live fault on {sig}"))
    rows = "".join(
        f'<tr><td>{html.escape(r["id"])}</td><td>{html.escape(r["name"])}</td>'
        f'<td><span class="badge {r["status"]}">{r["status"]}</span></td>'
        f'<td>{html.escape(r.get("detail", ""))}</td></tr>' for r in meta["checks"])
    faults = "".join(
        f'<tr><td>{html.escape(f["signal"])}</td><td>{html.escape(f["type"])}</td>'
        f'<td>{f["start"]:g} s</td><td>{f.get("end", "end")}</td><td>{f.get("value", "")}</td></tr>'
        for f in meta["faults"]) or '<tr><td colspan="5">none</td></tr>'
    ex = meta["exec_us"]
    parts = [
        f"<h1>{html.escape(meta['scenario'])} "
        f"<span class='badge {meta['verdict']}'>{meta['verdict'].upper()}</span></h1>",
        f"<p class='meta'>Controller <code>{html.escape(meta['controller'])}</code> on "
        f"<b>{html.escape(meta['target'])}</b> &middot; {meta['steps']} steps of {meta['dt'] * 1000:g} ms "
        f"&middot; {meta['wall_seconds']:.2f} s wall time &middot; {html.escape(meta['finished'])}</p>",
    ]
    parts.append(f"<p><b>Target reported by the controller side:</b> <code>{html.escape(meta.get('target_os', 'unknown'))}</code>"
                 + (" &middot; <b>emulated</b>: timing checks are informational" if meta.get("emulated") else "")
                 + "</p>")
    if meta.get("requirement"):
        parts.append(f"<p><b>Requirement:</b> {html.escape(meta['requirement'])}</p>")
    if meta.get("description"):
        parts.append(f"<p>{html.escape(meta['description'])}</p>")
    parts += [
        "<h2>Checks</h2><table><tr><th>ID</th><th>Check</th><th>Result</th><th>Measured</th></tr>"
        + rows + "</table>",
        "<h2>Injected faults</h2><table><tr><th>Signal</th><th>Type</th><th>Start</th><th>End</th>"
        "<th>Value</th></tr>" + faults + "</table>",
        "<h2>Inputs altered on the target</h2><p>Intervals where the controller saw a different value "
        "from the one the runner sent (scenario faults and faults written to <code>/dev/qsil</code> "
        "from the target shell).</p><table><tr><th>Signal</th><th>From</th><th>To</th></tr>"
        + ("".join(f"<tr><td>{html.escape(s)}</td><td>{a:.3f} s</td><td>{b:.3f} s</td></tr>"
                   for s, a, b in overrides) or "<tr><td colspan='3'>none</td></tr>") + "</table>",
        "<h2>Signals</h2>",
    ]
    for p in sc_plots:
        parts.append(_plot(trace, p["signals"], p.get("title", ", ".join(p["signals"])), bands))
    clock = ("ClockCycles() on the QNX target" if meta.get("target_kind") == "qnx"
             else "the host's monotonic clock (QueryPerformanceCounter or clock_gettime)")
    parts.append(
        f"<h2>Controller step time</h2><p>Time from when the controller resumed after its step was released to its next request (output publish), measured by the controller with {clock}: "
        f"min {ex['min']:.2f} us, median {ex['median']:.2f} us, p99 {ex['p99']:.2f} us, "
        f"p99.9 {ex['p999']:.2f} us, max {ex['max']:.2f} us.</p>")
    parts.append(_hist([x / 1000.0 for x in trace["exec_ns"]]))
    if compare_result:
        c = compare_result
        crow = "".join(
            f"<tr><td>{html.escape(s['signal'])}</td><td>{s['status']}</td>"
            f"<td>{'' if s.get('first_step') is None else s['first_step']}</td>"
            f"<td>{s.get('steps_not_bit_identical', '')}</td><td>{s.get('max_ulp', '')}</td>"
            f"<td>{_g(s.get('max_abs_diff', 0))}</td></tr>" for s in c["signals"])
        tol = []
        if c.get("tolerance"):
            tol.append(f"abs {c['tolerance']:g}")
        if c.get("ulp"):
            tol.append(f"{c['ulp']} ulp")
        parts.append(
            f"<h2>Back-to-back <span class='badge {'pass' if c['equivalent'] else 'fail'}'>"
            f"{'EQUIVALENT' if c['equivalent'] else 'DIFFERENT'}</span></h2>"
            f"<p>A: {html.escape(c['a']['target'])}<br>B: {html.escape(c['b']['target'])}<br>"
            f"Tolerance: {' or '.join(tol) if tol else 'bit-exact'}</p>"
            "<table><tr><th>Signal</th><th>Status</th><th>First step outside tolerance</th>"
            "<th>Steps not bit-identical</th><th>Max ulp</th><th>Max |A-B|</th></tr>"
            + crow + "</table>")
    doc = (f"<!doctype html><html lang='en'><head><meta charset='utf-8'>"
           f"<meta name='viewport' content='width=device-width,initial-scale=1'>"
           f"<title>qsil report</title><style>{CSS}</style></head><body><main>{''.join(parts)}"
           f"<p class='meta'>Generated by qsil.</p></main></body></html>")
    out = out or run_dir / "report.html"
    out.write_text(doc, encoding="utf-8")
    return out
