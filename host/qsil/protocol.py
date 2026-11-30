"""Runner side of the qsil wire protocol (see target/common/qsil_link.h)."""
from __future__ import annotations

import socket
import time


def to_hex(v: float) -> str:
    if v != v:
        return "nan"
    if v in (float("inf"), float("-inf")):
        return "inf" if v > 0 else "-inf"
    return float(v).hex()


def from_hex(s: str) -> float:
    s = s.strip()
    # exactly what the C side prints with %a or for non-finite values
    if s == "nan" or s == "-nan":
        return float("nan")
    if s in ("inf", "-inf"):
        return float(s)
    if not (s.startswith("0x") or s.startswith("-0x")):
        raise ValueError(f"not a hex float: {s!r}")
    return float.fromhex(s)


class ProtocolError(RuntimeError):
    pass


class Link:
    """One lockstep session with a controller (host build or QNX bus)."""

    def __init__(self, host: str, port: int, connect_timeout: float = 20.0, proc=None):
        deadline = time.monotonic() + connect_timeout
        last = None
        while True:
            try:
                self.sock = socket.create_connection((host, port), timeout=5.0)
                break
            except OSError as e:  # target not listening yet
                last = e
                if proc is not None and proc.poll() is not None:
                    raise ProtocolError(f"the controller exited (code {proc.returncode}) before listening on port {port}")
                if time.monotonic() > deadline:
                    raise ProtocolError(f"cannot connect to {host}:{port}: {last}")
                time.sleep(0.1)
        self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.sock.settimeout(30.0)
        self._buf = b""
        self.name = ""
        self.target = "unknown"
        self.inputs: list[str] = []
        self.outputs: list[str] = []

    def _line(self) -> str:
        while b"\n" not in self._buf:
            chunk = self.sock.recv(65536)
            if not chunk:
                raise ProtocolError("target closed the connection")
            self._buf += chunk
        line, self._buf = self._buf.split(b"\n", 1)
        try:
            return line.decode("ascii").rstrip("\r")
        except UnicodeDecodeError:
            raise ProtocolError(f"non-ASCII line from the target: {line[:40]!r}")

    def _send(self, text: str) -> None:
        self.sock.sendall(text.encode("ascii"))

    def handshake(self, dt_ns: int, faults: list[dict], check=None) -> None:
        """check(link), if given, runs once the controller's name and signals are known and
        before anything is configured, so a mismatch never starts a run on the target."""
        hello = self._line().split()
        if len(hello) < 2 or hello[0] != "QSIL" or hello[1] != "2":
            raise ProtocolError(f"unexpected greeting: {hello}")
        self.name = hello[2] if len(hello) > 2 else "controller"
        line = self._line()
        self.target = "unknown"
        if line.startswith("TARGET "):
            # OS identity measured on the target (uname on QNX), not a label we chose
            self.target = line[len("TARGET "):].strip()
            line = self._line()
        sig = line.split()
        if not sig or sig[0] != "SIGNALS":
            raise ProtocolError(f"expected SIGNALS, got {sig}")
        try:
            nin = int(sig[1])
            nout = int(sig[2 + nin])
        except (IndexError, ValueError):
            raise ProtocolError(f"malformed SIGNALS line: {sig}")
        if nin < 0 or nout < 0:
            raise ProtocolError(f"negative signal count in SIGNALS line: {sig}")
        if len(sig) != 3 + nin + nout:
            raise ProtocolError(f"SIGNALS line has {len(sig)} fields, expected {3 + nin + nout}")
        self.inputs = sig[2:2 + nin]
        self.outputs = sig[3 + nin:3 + nin + nout]
        if check is not None:
            check(self)
        bad = sorted({f["signal"] for f in faults} - set(self.inputs))
        if bad:
            # the target would refuse them and only say so on its own stderr
            raise ProtocolError(f"faults on {bad}, which are not inputs of '{self.name}' (inputs: {self.inputs})")
        msg = [f"CONFIG {dt_ns}"]
        for f in faults:
            msg.append("FAULT {signal} {type} {t0} {t1} {p}".format(
                signal=f["signal"], type=f["type"],
                t0=int(round(f["start"] * 1e9)),
                t1=int(round(f.get("end", 1e9) * 1e9)),
                p=to_hex(float(f.get("value", 0.0)))))
        msg.append("START")
        self._send("\n".join(msg) + "\n")
        ready = self._line()
        if ready != "READY":
            raise ProtocolError(f"target refused the configuration: {ready!r}")

    def step(self, k: int, t_ns: int, values: list[float]):
        self._send(f"STEP {k} {t_ns} " + " ".join(to_hex(v) for v in values) + "\n")
        parts = self._line().split()
        try:
            ok = len(parts) >= 3 and parts[0] == "OUT" and int(parts[1]) == k
            exec_ns = int(parts[2]) if ok else 0
        except ValueError:
            ok = False
        if not ok or exec_ns < 0:
            raise ProtocolError(f"bad reply to STEP {k}: {parts[:3]}")
        nout = len(self.outputs)
        if len(parts) != 3 + nout + len(self.inputs):
            raise ProtocolError(f"OUT {k} has {len(parts) - 3} values, expected {nout + len(self.inputs)}")
        try:
            outs = [from_hex(x) for x in parts[3:3 + nout]]
            seen = [from_hex(x) for x in parts[3 + nout:3 + nout + len(self.inputs)]]
        except ValueError:
            raise ProtocolError(f"OUT {k} carries a value that is not a number: {parts[3:]}")
        return outs, seen, exec_ns

    def end(self) -> None:
        try:
            self._send("END\n")
            self._line()  # BYE
        finally:
            self.sock.close()
