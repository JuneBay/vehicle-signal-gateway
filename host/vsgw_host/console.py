"""Host console: streams frames to the QNX gateway, receives its telemetry
and serves a live dashboard on http://127.0.0.1:8080/.

    python -m vsgw_host.console --target 192.168.7.2

Standard library only.
"""
from __future__ import annotations

import argparse
import json
import socket
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

from .sim import Simulator, SimState
from .wire import PORT_CTRL, PORT_STATS, Catalogue

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent.parent


class Hub:
    """Latest telemetry plus a condition variable for SSE clients."""

    def __init__(self) -> None:
        self.cond = threading.Condition()
        self.latest: dict | None = None
        self.version = 0
        self.last_rx = 0.0

    def publish(self, obj: dict) -> None:
        with self.cond:
            self.latest = obj
            self.version += 1
            self.last_rx = time.time()
            self.cond.notify_all()


def telemetry_loop(hub: Hub, sim_state: SimState, bind: str) -> None:
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.bind((bind, PORT_STATS))
    while True:
        data, _ = sock.recvfrom(65535)
        try:
            obj = json.loads(data.decode("utf-8"))
        except ValueError:
            continue
        obj["host"] = {
            "speedup": sim_state.speedup,
            "comfort_flood": sim_state.comfort_flood,
            "frames_sent": sim_state.frames_sent,
        }
        hub.publish(obj)


def make_handler(hub: Hub, sim_state: SimState, target: str):
    ctrl = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)

    class Handler(BaseHTTPRequestHandler):
        def log_message(self, fmt, *args):  # keep the console quiet
            pass

        def _send(self, code: int, body: bytes, ctype: str) -> None:
            self.send_response(code)
            self.send_header("Content-Type", ctype)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            self.wfile.write(body)

        def do_GET(self):
            if self.path in ("/", "/index.html"):
                self._send(200, (HERE / "static" / "index.html").read_bytes(), "text/html; charset=utf-8")
            elif self.path == "/events":
                self.send_response(200)
                self.send_header("Content-Type", "text/event-stream")
                self.send_header("Cache-Control", "no-store")
                self.end_headers()
                seen = -1
                try:
                    while True:
                        with hub.cond:
                            hub.cond.wait_for(lambda: hub.version != seen, timeout=2.0)
                            obj, seen = hub.latest, hub.version
                        payload = json.dumps(obj if obj else {"waiting": True})
                        self.wfile.write(f"data: {payload}\n\n".encode())
                        self.wfile.flush()
                except (BrokenPipeError, ConnectionResetError):
                    return
            else:
                self._send(404, b"not found", "text/plain")

        def do_POST(self):
            if self.path != "/cmd":
                self._send(404, b"not found", "text/plain")
                return
            length = int(self.headers.get("Content-Length", "0"))
            try:
                req = json.loads(self.rfile.read(length) or b"{}")
            except ValueError:
                self._send(400, b"bad json", "text/plain")
                return
            kind = req.get("kind")
            if kind == "flood":
                sim_state.comfort_flood = max(1, min(200, int(req.get("value", 1))))
            elif kind == "speedup":
                sim_state.speedup = max(0.1, min(50.0, float(req.get("value", 1))))
            elif kind == "target":
                # forwarded verbatim to the gateway control port
                text = str(req.get("text", ""))[:120]
                ctrl.sendto(text.encode(), (target, PORT_CTRL))
            else:
                self._send(400, b"unknown kind", "text/plain")
                return
            self._send(200, b"ok", "text/plain")

    return Handler


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--target", required=True, help="IP address of the QNX target")
    ap.add_argument("--spec", default=str(ROOT / "spec" / "vehicle.json"))
    ap.add_argument("--speedup", type=float, default=1.0, help="frame-rate multiplier")
    ap.add_argument("--http", type=int, default=8080)
    ap.add_argument("--bind", default="0.0.0.0", help="address for incoming telemetry")
    args = ap.parse_args()

    cat = Catalogue.load(args.spec)
    state = SimState(speedup=args.speedup)
    hub = Hub()
    Simulator(cat, args.target, state).start()
    threading.Thread(target=telemetry_loop, args=(hub, state, args.bind), daemon=True).start()
    srv = ThreadingHTTPServer(("127.0.0.1", args.http), make_handler(hub, state, args.target))
    print(f"streaming to {args.target}; dashboard on http://127.0.0.1:{args.http}/")
    srv.serve_forever()


if __name__ == "__main__":
    main()
