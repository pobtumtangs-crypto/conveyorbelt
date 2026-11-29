#!/usr/bin/env python3
"""End-to-end bridge test: real server code + virtual serial (socat PTY pair).

Runs the actual server module on a scratch port with list_ports() monkeypatched
to the PTY path (test only; product files untouched). Mock ESP32 on the other end.

Verifies:
  - /api/connect opens the virtual port
  - /api/send commands reach the firmware (PING -> pong, SPD/DIR/START/STATUS)
  - telemetry flows back over the SSE /api/stream endpoint
  - /api/disconnect closes the port
"""
import importlib.util
import json
import os
import queue
import sys
import threading
import time
import urllib.request

PTY = sys.argv[1] if len(sys.argv) > 1 else "/dev/pts/7"  # bridge end; mock on the other end
PORT = int(os.environ.get("E2E_PORT", "8081"))
BASE = f"http://127.0.0.1:{PORT}"

def post(path, payload):
    req = urllib.request.Request(
        BASE + path,
        data=json.dumps(payload).encode(),
        headers={"Content-Type": "application/json"},
        method="POST",
    )
    with urllib.request.urlopen(req, timeout=10) as r:
        return json.loads(r.read())

def get(path):
    with urllib.request.urlopen(BASE + path, timeout=10) as r:
        return json.loads(r.read())

def main():
    # Import the REAL server module from the project root (portable path)
    path = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "server.py")
    spec = importlib.util.spec_from_file_location("conveyor_server", path)
    server = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(server)

    # Test-only patch: pretend the virtual PTY is the board
    server.bridge.list_ports = lambda: [PTY]

    httpd = server.ThreadingHTTPServer(("127.0.0.1", PORT), server.ConveyorHandler)

    sse_events = queue.Queue()
    stop_sse = threading.Event()

    def sse_reader():
        req = urllib.request.Request(BASE + "/api/stream")
        with urllib.request.urlopen(req, timeout=30) as r:
            event = None
            for raw in r:
                line = raw.decode().strip()
                if line.startswith("event:"):
                    event = line[6:].strip()
                elif line.startswith("data:") and event:
                    sse_events.put((event, line[5:].strip()))
                    event = None
                if stop_sse.is_set():
                    return

    t = threading.Thread(target=sse_reader, daemon=True)
    t.start()
    time.sleep(0.3)

    httpd_thread = threading.Thread(target=httpd.serve_forever, daemon=True)
    httpd_thread.start()
    time.sleep(0.3)

    results = []
    def check(name, cond, detail=""):
        results.append((name, bool(cond), detail))
        print(f"[{'PASS' if cond else 'FAIL'}] {name} {detail}")

    try:
        # 1. ports visible through API
        ports = get("/api/ports")
        check("api/ports lists virtual port", ports["ports"] == [PTY], str(ports))

        # 2. connect
        r = post("/api/connect", {})
        check("api/connect opens port", r.get("ok") is True and r.get("port") == PTY, str(r))

        # 3. wait for SSE status event with connected=true (initial event fires before connect)
        deadline = time.time() + 5
        got = None
        while time.time() < deadline:
            ev, data = sse_events.get(timeout=5)
            if ev == "status" and json.loads(data).get("connected") is True:
                got = json.loads(data)
                break
        check("SSE status connected=true", got is not None and got.get("port") == PTY, str(got))

        # 4. PING -> pong over serial via SSE
        post("/api/send", {"cmd": "PING"})
        deadline = time.time() + 5
        got = None
        while time.time() < deadline:
            ev, data = sse_events.get(timeout=5)
            if ev == "serial" and '"pong"' in data:
                got = json.loads(data)
                break
        check("PING -> pong via SSE", got is not None and got.get("type") == "pong", str(got))

        # 5. SPD:75
        post("/api/send", {"cmd": "SPD:75"})
        deadline = time.time() + 5
        got = None
        while time.time() < deadline:
            ev, data = sse_events.get(timeout=5)
            if ev == "serial" and '"telemetry"' in data:
                d = json.loads(data)
                if d.get("target") == 75.0:
                    got = d
                    break
        check("SPD:75 -> telemetry target=75", got is not None, str(got))

        # 6. START
        post("/api/send", {"cmd": "START"})
        deadline = time.time() + 5
        got = None
        while time.time() < deadline:
            ev, data = sse_events.get(timeout=5)
            if ev == "serial" and '"telemetry"' in data:
                d = json.loads(data)
                if d.get("run") is True:
                    got = d
                    break
        check("START -> telemetry run=true", got is not None, str(got))

        # 7. PINS command
        post("/api/send", {"cmd": "PINS:2,7,8,9,10"})
        deadline = time.time() + 5
        got = None
        while time.time() < deadline:
            ev, data = sse_events.get(timeout=5)
            if ev == "serial" and '"telemetry"' in data:
                d = json.loads(data)
                if d.get("pins") == [2, 7, 8, 9, 10]:
                    got = d
                    break
        check("PINS:2,7,8,9,10 -> echoed in telemetry", got is not None, str(got))

        # 8. STATUS request gets immediate telemetry
        post("/api/send", {"cmd": "STATUS"})
        deadline = time.time() + 5
        got = None
        while time.time() < deadline:
            ev, data = sse_events.get(timeout=5)
            if ev == "serial" and '"telemetry"' in data:
                got = json.loads(data)
                break
        check("STATUS -> telemetry", got is not None, str(got))

        # 9. disconnect
        r = post("/api/disconnect", {})
        check("api/disconnect ok", r.get("ok") is True, str(r))
        ev, data = sse_events.get(timeout=5)
        d = json.loads(data)
        check("SSE status connected=false", ev == "status" and d.get("connected") is False, f"{ev} {d}")

        # 10. send after disconnect fails cleanly
        try:
            post("/api/send", {"cmd": "PING"})
            check("send after disconnect errors", False, "no error raised")
        except urllib.error.HTTPError as e:
            body = json.loads(e.read())
            check("send after disconnect errors", e.code == 500 and body.get("ok") is False, str(body))
    finally:
        stop_sse.set()
        httpd.shutdown()
        httpd.server_close()

    failed = [n for n, ok, _ in results if not ok]
    print(f"\n{len(results) - len(failed)}/{len(results)} passed")
    for n, ok, d in results:
        if not ok:
            print(f"  FAILED: {n} :: {d}")
    sys_exit(0 if not failed else 1)

def sys_exit(code):
    import sys
    sys.exit(code)

if __name__ == "__main__":
    main()