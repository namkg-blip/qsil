"""qsil paced: run the paced (timer-pulse) comparison on a QNX target and report it.

Runs target/qnx/qsil-paced.sh over ssh, keeps its full output, parses the
"paced-json:" line of every run into run.json and renders a report.html with
one deadline check per run (deadline misses at most --max-miss percent).
"""
from __future__ import annotations

import datetime as _dt
import html
import json
import shlex
import subprocess
from pathlib import Path

# Windows' bundled OpenSSH can fail with "Corrupted MAC on input" against QEMU
# user networking with the default cipher; these are safe everywhere.
CRYPTO = ["-c", "aes128-ctr", "-o", "MACs=hmac-sha2-256"]


def run_remote(host: str, port: int, key: str, controller: str, period_us: int, steps: int,
               remote_dir: str, log_path: Path) -> list[dict]:
    base = ["ssh", "-i", key, "-o", "BatchMode=yes", "-o", "StrictHostKeyChecking=accept-new", *CRYPTO,
            "-p", str(port), f"root@{host}"]
    script = shlex.quote(f"{remote_dir}/qsil-paced.sh")
    cmd = base + [f"{script} {shlex.quote(controller)} {int(period_us)} {int(steps)}"]
    runs: list[dict] = []
    with open(log_path, "w", encoding="utf-8") as log:
        p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        try:
            for _ in _lines(p, log, runs):
                pass
        except BaseException:
            # Ctrl-C or a failure here (e.g. a truncated paced-json line): the remote script keeps
            # running when only the local ssh dies, so stop it and its load first
            pidfile = shlex.quote(f"{remote_dir}/paced.pid")
            try:
                subprocess.run(base + [f"kill -TERM $(cat {pidfile}) 2>/dev/null"], timeout=30)
            except (subprocess.TimeoutExpired, OSError):
                print(f"could not stop the remote run; kill the pid in {remote_dir}/paced.pid on the target")
            finally:
                p.kill()
                p.wait()
            raise
        rc = p.wait()
    if rc != 0:
        raise RuntimeError(f"qsil-paced.sh failed (exit {rc}), see {log_path}")
    return runs


def _lines(p, log, runs):
    label = None
    for line in p.stdout:
        log.write(line)
        print(line, end="", flush=True)
        if line.startswith("=== "):
            label = line[4:].strip()
        elif line.startswith("paced-json: "):
            data = json.loads(line[len("paced-json: "):])
            data["label"] = label
            runs.append(data)
        yield line


def _pct(x) -> str:
    return "n/a" if x is None else f"{x:.1f}%"


def evaluate(runs: list[dict], max_miss_pct: float) -> None:
    for r in runs:
        pct = 100.0 * r["late"] / r["steps"] if r["steps"] else 100.0
        r["miss_pct"] = pct
        if not r["steps"]:
            r["verdict"] = "fail"  # a run without steps proves nothing
        elif "reference only" in (r.get("label") or ""):
            r["verdict"] = "info"  # shown, not judged
        else:
            r["verdict"] = "pass" if pct <= max_miss_pct else "fail"
        # releases against the nominal schedule: shows when the timer itself fell behind
        released = r.get("released", r["steps"])  # releases counted by the bus (older runs: steps)
        r["released_pct"] = 100.0 * released / r["nominal_periods"] if r.get("nominal_periods") else None


def _bar(value: float, scale: float, color: str, width: int = 260) -> str:
    w = 0 if scale <= 0 else max(1, int(min(value, scale) / scale * width)) if value > 0 else 0
    return (f'<svg width="{width}" height="14"><rect width="{width}" height="14" fill="#eef1f5"/>'
            f'<rect width="{w}" height="14" fill="{color}"/></svg>')


def report(out: Path, runs: list[dict], meta: dict) -> Path:
    period = meta["period_us"]
    resp_scale = max([period * 2] + [r["resp_us"]["p99"] for r in runs if r.get("resp_us")])
    rows = []
    for r in runs:
        cls = {"pass": "p", "fail": "f"}.get(r["verdict"], "i")
        badge = f'<span class="b {cls}">{r["verdict"]}</span>'
        rows.append(
            "<tr>"
            f"<td>{html.escape(r['label'] or '')}</td>"
            f"<td>{r['late']} of {r['steps']} ({r['miss_pct']:.2f}%)<br>{_bar(r['miss_pct'], 100, '#d9534f')}</td>"
            f"<td>{r['resp_us']['p50']:.0f} / {r['resp_us']['p99']:.0f} / {r['resp_us']['max']:.0f}<br>"
            f"{_bar(r['resp_us']['p99'], resp_scale, '#3b6fd6')}</td>"
            f"<td>{r['step_us']['p50']:.1f} / {r['step_us']['p99']:.1f}</td>"
            f"<td>{r['not_ready']} of {r['pulses']}; mean interval {r['interval_us']['mean']:.0f} us; "
            f"{_pct(r.get('released_pct'))} of nominal periods released</td>"
            f"<td>{badge}</td></tr>")
    doc = f"""<!doctype html><html><head><meta charset="utf-8"><title>qsil paced: {html.escape(meta['controller'])}</title>
<style>body{{font:14px system-ui,sans-serif;margin:24px;color:#1d2430}}table{{border-collapse:collapse}}
td,th{{border:1px solid #d8dde6;padding:6px 8px;vertical-align:top;text-align:left}}th{{background:#f3f5f9}}
.b{{padding:2px 8px;border-radius:10px;color:#fff;font-weight:600}}.p{{background:#1f8f4e}}.f{{background:#c0392b}}.i{{background:#5b6b80}}
.note{{color:#566;max-width:900px}}</style></head><body>
<h1>Paced runs: {html.escape(meta['controller'])}, period {period} us</h1>
<p>Target reported by the bus: <code>{html.escape(meta['target'])}</code>. Recorded {meta['finished']}.</p>
<p class="note">A QNX timer pulse releases one step per period. A step is a deadline miss when its response time
(measured by the bus from the release to the controller's next request) exceeds the period. Check per run: deadline
misses at most {meta['max_miss_pct']:g}%. On an emulator (QEMU) the absolute times are not hardware timing; compare
the runs with each other. Run 0 (idle) is for reference; runs 1 to 3 keep every CPU busy. The check counts late steps;
when the timer itself falls behind (fewer releases than nominal periods, shown per run), the missing releases are not
counted as misses, so read that column too.</p>
<table><tr><th>Run</th><th>Deadline misses</th><th>Response time p50 / p99 / max (us)</th>
<th>Controller step time p50 / p99 (us)</th><th>Timer: pulses that found it not ready; releases</th><th>Check</th></tr>
{''.join(rows)}</table>
<p>Full output: <code>paced.log</code>. Generated by qsil.</p></body></html>"""
    path = out / "report.html"
    path.write_text(doc, encoding="utf-8")
    return path


class _HostTimerResolution:
    """On a Windows host, ask for 1 ms timer resolution while a QEMU target is paced.

    QEMU on Windows takes its timers from the host; at Windows' default resolution
    (about 15.6 ms) an emulated guest delivers a 2 ms periodic timer only every
    few ticks. Real targets are not affected; this only keeps the emulator honest.
    """

    def __enter__(self):
        self.on = False
        try:
            import ctypes
            self.winmm = ctypes.WinDLL("winmm")
            self.on = self.winmm.timeBeginPeriod(1) == 0
        except (AttributeError, OSError):
            pass
        return self

    def __exit__(self, *exc):
        if self.on:
            self.winmm.timeEndPeriod(1)


def cmd_paced(a) -> int:
    import math
    if not (math.isfinite(a.max_miss) and 0 <= a.max_miss <= 100):
        raise ValueError("--max-miss must be a percentage from 0 to 100")
    if not (100 <= a.period <= 10_000_000) or not (1 <= a.steps <= 10_000_000):
        raise ValueError("--period must be 100 to 10,000,000 us and --steps 1 to 10,000,000 (the bus's limits)")
    stamp = _dt.datetime.now().strftime("%Y%m%d-%H%M%S")
    out = Path(a.out or f"runs/paced-{stamp}")
    out.mkdir(parents=True, exist_ok=True)
    with _HostTimerResolution() as hr:
        if hr.on:
            print("host: Windows timer resolution set to 1 ms while the paced runs last (matters only for a QEMU target on this PC)")
        runs = run_remote(a.host, a.ssh_port, a.key, a.controller, a.period, a.steps, a.dir, out / "paced.log")
    if not runs:
        print("no paced results in the output")
        return 2
    evaluate(runs, a.max_miss)
    meta = {"controller": runs[0]["controller"], "period_us": a.period, "steps": a.steps,
            "target": runs[0]["target"], "max_miss_pct": a.max_miss,
            "finished": _dt.datetime.now().isoformat(timespec="seconds"), "runs": runs}
    from .runner import dump_json
    dump_json(out / "run.json", meta)
    rep = report(out, runs, meta)
    print("\nPACED SUMMARY")
    for r in runs:
        print(f"  {r['verdict'].upper():<5} {r['label']}: {r['late']} of {r['steps']} steps late "
              f"({r['miss_pct']:.2f}%), response p50 {r['resp_us']['p50']:.0f} us, p99 {r['resp_us']['p99']:.0f} us, "
              f"{_pct(r.get('released_pct'))} of nominal periods released")
    print(f"  report: {rep}")
    return 1 if any(r["verdict"] == "fail" for r in runs) else 0
