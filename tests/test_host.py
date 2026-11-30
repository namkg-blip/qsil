"""Unit tests for the host runner (no QNX target needed).

Run from the repository root:  python -m unittest discover -s tests -v
The host-suite test runs only when tools/build.py host has been run.
"""
import math
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "host"))

from qsil import checks, compare, scenario  # noqa: E402
from qsil import paced  # noqa: E402
from qsil import protocol, runner  # noqa: E402
from qsil.plants import load_plant  # noqa: E402


class UlpTests(unittest.TestCase):
    def test_identical(self):
        self.assertEqual(compare.ulp_distance(1.0, 1.0), 0)

    def test_neighbours(self):
        self.assertEqual(compare.ulp_distance(1.0, math.nextafter(1.0, 2.0)), 1)
        self.assertEqual(compare.ulp_distance(-1.0, math.nextafter(-1.0, -2.0)), 1)

    def test_signed_zero(self):
        self.assertEqual(compare.ulp_distance(0.0, -0.0), 0)

    def test_across_zero(self):
        tiny = math.nextafter(0.0, 1.0)
        self.assertEqual(compare.ulp_distance(-tiny, tiny), 2)


class SameTests(unittest.TestCase):
    def test_bit_exact_default(self):
        self.assertTrue(compare._same(1.5, 1.5, 0.0, 0))
        self.assertFalse(compare._same(1.0, math.nextafter(1.0, 2.0), 0.0, 0))

    def test_either_tolerance_accepts(self):
        # near zero only the absolute bound helps, for large values only the ulp bound
        a, b = 2.0e-6, 2.0e-6 + 1.6e-14
        self.assertFalse(compare._same(a, b, 0.0, 32))
        self.assertTrue(compare._same(a, b, 1e-12, 32))
        big = 6372.279134170765
        other = big + 26 * (math.nextafter(big, 1e9) - big)
        self.assertFalse(compare._same(big, other, 1e-12, 0))
        self.assertTrue(compare._same(big, other, 1e-12, 32))

    def test_nan(self):
        nan = float("nan")
        self.assertTrue(compare._same(nan, nan, 0.0, 0))
        self.assertFalse(compare._same(nan, 1.0, 1e9, 10**9))


class CheckTests(unittest.TestCase):
    TRACE = {"t": [0.0, 1.0, 2.0], "x": [0.0, float("nan"), 1.0], "r": [0.0, 0.0, 1.0]}

    def test_within_fails_on_nan(self):
        res = checks.evaluate(self.TRACE, [{"id": "W", "name": "w", "type": "within", "signal": "x",
                                            "lo": 0, "hi": 2}], "host")
        self.assertEqual(res[0]["status"], "fail")

    def test_track_fails_on_nan(self):
        res = checks.evaluate(self.TRACE, [{"id": "T", "name": "t", "type": "track", "signal": "x",
                                            "ref": "r", "tol": 1}], "host")
        self.assertEqual(res[0]["status"], "fail")

    def test_reaches(self):
        tr = {"t": [0.0, 0.01, 0.02, 0.03], "y": [0, 0, 1, 1]}
        res = checks.evaluate(tr, [{"id": "R", "name": "r", "type": "reaches", "signal": "y", "value": 1,
                                    "after": 0.0, "within": 0.025}], "host")
        self.assertEqual(res[0]["status"], "pass")

    def test_exec_time_info_when_emulated(self):
        tr = {"t": [0.0, 1.0], "exec_ns": [1000, 900000]}
        res = checks.evaluate(tr, [{"id": "E", "name": "e", "type": "exec_time", "max_us": 200}], "qnx",
                              emulated=True)
        self.assertEqual(res[0]["status"], "info")


class PacedTests(unittest.TestCase):
    def test_deadline_check(self):
        runs = [{"late": 5, "steps": 1000}, {"late": 300, "steps": 1000}, {"late": 0, "steps": 0},
                {"late": 90, "steps": 1000, "label": "0 idle (reference only)"}]
        paced.evaluate(runs, 1.0)
        # a run without steps fails; a reference run is shown, not judged
        self.assertEqual([r["verdict"] for r in runs], ["pass", "fail", "fail", "info"])
        self.assertEqual(paced._pct(runs[2].get("released_pct")), "n/a")  # no crash without a schedule
        self.assertAlmostEqual(runs[1]["miss_pct"], 30.0)


class ScenarioTests(unittest.TestCase):
    def test_all_example_scenarios_load(self):
        files = sorted((ROOT / "scenarios").rglob("*.toml"))
        self.assertGreaterEqual(len(files), 6)
        for f in files:
            sc = scenario.load(f)
            self.assertTrue(sc.name)
            self.assertGreater(sc.steps, 0)
            load_plant(sc.plant_model)  # known plant



class _FakeSock:
    def sendall(self, data):
        pass


def _link(lines):
    """A Link that reads the given lines, without a network connection."""
    ln = object.__new__(protocol.Link)
    ln.sock, ln._buf = _FakeSock(), ("\n".join(lines) + "\n").encode("ascii")
    ln.name, ln.target, ln.inputs, ln.outputs = "", "unknown", [], []
    return ln


class ProtocolTests(unittest.TestCase):
    def test_hex_round_trip(self):
        for v in (0.0, -0.0, 1.5, -2.2250738585072014e-308, 5e-324, 1e308, math.inf, -math.inf):
            self.assertEqual(protocol.from_hex(protocol.to_hex(v)), v)
        self.assertTrue(math.isnan(protocol.from_hex(protocol.to_hex(math.nan))))

    def test_malformed_signals_lines(self):
        for sig in ("SIGNALS", "SIGNALS x", "SIGNALS -1 a 0", "SIGNALS 1 a -2 b", "SIGNALS 1 a 1"):
            with self.assertRaises(protocol.ProtocolError, msg=sig):
                _link(["QSIL 2 c", sig]).handshake(10_000_000, [])

    def test_malformed_out_lines(self):
        for out in ("", "OUT", "OUT 0", "OUT abc 5 0x1p+0 0x1p+0", "OUT 1 5 0x1p+0 0x1p+0", "OUT 0 5 0x1p+0"):
            ln = _link([out])
            ln.inputs, ln.outputs = ["u"], ["y"]
            with self.assertRaises(protocol.ProtocolError, msg=out):
                ln.step(0, 0, [1.0])

    def test_target_parse(self):
        self.assertEqual(runner.Target.parse("qnx:10.0.0.2:7701").port, 7701)
        self.assertEqual(runner.Target.parse("qnx:10.0.0.2", 7705).addr, "10.0.0.2")
        self.assertEqual(runner.Target.parse("host:build/host/cruise").exe, "build/host/cruise")
        with self.assertRaises(ValueError):
            runner.Target.parse("board:x")


class CommittedFindingTest(unittest.TestCase):
    """The aarch64 finding, re-checked from the committed trace pair (no QNX needed)."""
    RUN = ROOT / "runs" / "thermal-qnx-aarch64-vs-host" / "02_ntc_open"

    def test_tolerances(self):
        ref, qnx = self.RUN / "ref", self.RUN / "qnx"
        self.assertFalse(compare.compare(ref, qnx)["equivalent"])
        self.assertFalse(compare.compare(ref, qnx, tol=1e-12)["equivalent"])
        self.assertFalse(compare.compare(ref, qnx, ulp=32)["equivalent"])
        self.assertTrue(compare.compare(ref, qnx, tol=1e-12, ulp=32)["equivalent"])

    def test_negative_tolerance_rejected(self):
        with self.assertRaises(ValueError):
            compare.compare(self.RUN / "ref", self.RUN / "qnx", tol=-1.0)


class ScenarioValidationTests(unittest.TestCase):
    BASE = """[scenario]
name = "v"
controller = "cruise"
dt = 0.01
duration = 1.0
[plant]
model = "vehicle"
"""

    def _load(self, extra):
        with tempfile.TemporaryDirectory() as tmp:
            f = Path(tmp) / "s.toml"
            f.write_text(self.BASE + extra, encoding="utf-8")
            return scenario.load(f)

    def test_check_missing_key(self):
        with self.assertRaises(ValueError):
            self._load('[[check]]\ntype = "track"\nsignal = "v_set"\n')

    def test_reaches_bad_op(self):
        with self.assertRaises(ValueError):
            self._load('[[check]]\ntype = "reaches"\nsignal = "x"\nvalue = 1\nafter = 0\nwithin = 1\nop = "=>"\n')

    def test_fault_timing(self):
        with self.assertRaises(ValueError):
            self._load('[[fault]]\nsignal = "brake"\ntype = "stuck"\nstart = -1.0\n')
        with self.assertRaises(ValueError):
            self._load('[[fault]]\nsignal = "brake"\ntype = "stuck"\nstart = 2.0\nend = 1.0\n')

    def test_valid_and_shorter_than_one_step(self):
        self.assertEqual(self._load("").steps, 100)
        self.BASE = self.BASE.replace("duration = 1.0", "duration = 0.001")
        with self.assertRaises(ValueError):
            self._load("")

    def test_unknown_keys_and_unbounded_within(self):
        with self.assertRaises(ValueError):  # "min" is not a within key: it must not pass silently
            self._load('[[check]]\ntype = "within"\nsignal = "x"\nmin = 0\n')
        with self.assertRaises(ValueError):  # within without any bound
            self._load('[[check]]\ntype = "within"\nsignal = "x"\n')
        with self.assertRaises(ValueError):  # misspelt fault key
            self._load('[[fault]]\nsignal = "brake"\ntype = "stuck"\nstart = 1.0\nvalu = 3\n')

    def test_fault_on_unknown_input(self):
        ln = _link(["QSIL 2 cruise", "SIGNALS 1 brake 1 torque_cmd"])
        with self.assertRaises(protocol.ProtocolError):
            ln.handshake(10_000_000, [{"signal": "brakes", "type": "stuck", "start": 1.0}])

    def test_strict_hex_tokens(self):
        for bad in ("10", "1.5", "banana", "info", "infinity"):
            with self.assertRaises(ValueError, msg=bad):
                protocol.from_hex(bad)

class HostSuiteTest(unittest.TestCase):
    """End to end on the host build: every example scenario must pass."""

    def test_host_suites(self):
        exe = ROOT / "build" / "host" / ("cruise.exe" if os.name == "nt" else "cruise")
        if not exe.exists():
            self.skipTest("run 'python tools/build.py host' first")
        env = dict(os.environ, PYTHONPATH=str(ROOT / "host"))
        with tempfile.TemporaryDirectory() as tmp:
            for folder in ("cruise", "thermal"):
                r = subprocess.run([sys.executable, "-m", "qsil", "suite", "--scenarios", f"scenarios/{folder}",
                                    "--target", "host:build/host/{controller}", "--port", "7795",
                                    "--out", str(Path(tmp) / folder)], cwd=ROOT, env=env,
                                   capture_output=True, text=True, timeout=600)
                self.assertEqual(r.returncode, 0, r.stdout + r.stderr)


if __name__ == "__main__":
    unittest.main()
