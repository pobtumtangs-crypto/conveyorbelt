#!/usr/bin/env python3
"""Mock ESP32-C3 firmware — speaks the same serial protocol as esp32c3_conveyor.ino.

Connected on one end of the socat PTY pair. Used by the end-to-end bridge test.
Protocol mirrors the .ino: newline-terminated commands in, JSON out.
"""
import json
import sys
import threading
import time
import os

# Simulated firmware state (mirrors .ino globals)
state = {
    "running": False,
    "estop": False,
    "dir": "FWD",
    "target": 50.0,
    "actual": 0.0,
    "pins": [3, 4, 5, 6, 7],
    "pwm": 0,
    "ramp": 200,
    "timer_rem": 0,
    "items": 0,
    "minpwm": 135,
}

lock = threading.RLock()

def telemetry():
    with lock:
        return json.dumps({
            "type": "telemetry",
            "run": state["running"],
            "estop": state["estop"],
            "dir": state["dir"],
            "target": round(state["target"], 1),
            "actual": round(state["actual"], 1),
            "pwm": state["pwm"],
            "ramp": state["ramp"],
            "timerRem": state["timer_rem"],
            "items": state["items"],
            "uptime": 1,
            "pins": state["pins"],
        }, separators=(",", ":"))

def ack(cmd, msg):
    return json.dumps({"type": "ack", "cmd": cmd, "msg": msg}, separators=(",", ":"))

def handle(line):
    """Return list of reply lines for one command (mirrors processCommand)."""
    with lock:
        u = line.upper()
        if u == "PING":
            return ['{"type":"pong","board":"ESP32-C3"}']
        if u == "STATUS":
            return [telemetry()]
        if u == "ESTOP":
            state.update(estop=True, running=False, actual=0.0, pwm=0)
            return [ack("ESTOP", "Emergency stop latched"), telemetry()]
        if u == "RESET":
            state.update(estop=False, running=False, actual=0.0, pwm=0)
            return [ack("RESET", "E-Stop cleared"), telemetry()]
        if u == "START":
            if not state["estop"]:
                state["running"] = True
                state["actual"] = state["target"]
                state["pwm"] = int(state["minpwm"] + state["target"] / 100 * 120)
                return [ack("START", "Conveyor started"), telemetry()]
            return [ack("ERROR", "Cannot start while E-STOP is active"), telemetry()]
        if u == "STOP":
            state.update(running=False, actual=0.0, pwm=0)
            return [ack("STOP", "Conveyor stopping"), telemetry()]
        if u.startswith("SPD:"):
            v = float(line[4:])
            state["target"] = min(100.0, max(0.0, v))
            if state["running"]:
                state["actual"] = state["target"]
                state["pwm"] = int(state["minpwm"] + state["target"] / 100 * 120)
            return [telemetry()]
        if u.startswith("DIR:"):
            state["dir"] = "REV" if "REV" in u else "FWD"
            return [ack("DIR", "Direction set"), telemetry()]
        if u.startswith("TIMER:"):
            state.update(running=True, actual=state["target"])
            return [ack("TIMER", "Timed run started"), telemetry()]
        if u.startswith("PINS:"):
            vals = [int(x) for x in line[5:].split(",") if x != ""]
            state["pins"] = vals
            return [ack("PINS", "GPIO pin configuration updated"), telemetry()]
        if u == "RESET_COUNT":
            state["items"] = 0
            return [ack("RESET_COUNT", "Item counter reset to 0"), telemetry()]
        return [ack("UNKNOWN", line)]

def main():
    port = sys.argv[1]
    log = open("/tmp/opencode/conveyor-tests/mock_trace.log", "a", buffering=1)
    log.write(f"MOCK START on {port}\n")
    fd = os.open(port, os.O_RDWR | os.O_NOCTTY)
    buf = b""
    while True:
        chunk = os.read(fd, 1024)
        if not chunk:
            time.sleep(0.05)
            continue
        buf += chunk
        while b"\n" in buf:
            line, buf = buf.split(b"\n", 1)
            text = line.decode().strip()
            if text:
                log.write(f"RECV: {text!r}\n")
                for reply in handle(text):
                    os.write(fd, (reply + "\n").encode())
                    log.write(f"SEND: {reply!r}\n")

if __name__ == "__main__":
    main()