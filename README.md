# Conveyor Belt Controller — ESP32-C3 + Local Web UI

Control a DC conveyor belt from a **local website** running on your computer.
The firmware runs on an ESP32-C3 (USB-C) connected to an H-bridge motor driver;
a small Python server bridges **any browser** (Firefox, Chrome, Edge, Safari, Brave)
to the board over USB-C serial — no browser extension or Web Serial API required.

![Screenshot](docs/screenshot.png)

## What's in the box

| Component | File | Purpose |
|---|---|---|
| Firmware | `esp32c3_conveyor/esp32c3_conveyor.ino` | Arduino sketch for ESP32-C3: motor control, ramping, E-stop, timed runs, item counter, 10 Hz telemetry |
| Serial bridge | `server.py` | Local HTTP + USB-C serial bridge on port 8080 (browser ⇄ board) |
| Web UI | `index.html`, `app.js`, `styles.css` | Dashboard: live belt animation, speed/direction/timer controls, E-stop, pin setup |
| Host tests | `tests/` | Firmware scenario tests (real `.ino`), bridge end-to-end tests, mock board |

## Architecture

```
Browser  http://localhost:8080  ─┐
      │  1. UI events            │
      ▼                          │
 server.py ── USB-C serial (115200)
      │  2. HTTP /api/send       │    3. SSE /api/stream (telemetry)
      ▼                          ▼
 ESP32-C3 firmware ── H-bridge ── DC motor (conveyor belt)
 • START/STOP/ESTOP • SPD/DIR/RAMP/TIMER
 • pin reconfig at runtime • IR item counting
```

## Quick start

**1. Flash the ESP32-C3** (Arduino IDE): open `esp32c3_conveyor/esp32c3_conveyor.ino`, select board *ESP32C3 Dev Module*, set **USB CDC On Boot: Enabled**, upload. The sketch compiles cleanly with both ESP32 Arduino core **2.x and 3.x** (`arduino-cli compile --fqbn esp32:esp32:esp32c3 esp32c3_conveyor`).

**2. Start the web app:**

```bash
python3 server.py
# Conveyor Control Server running at http://localhost:8080
```

**3. Open http://localhost:8080**, plug the board in, click **Connect USB-C**. The badge turns green once telemetry arrives; the belt buttons go live.

## Wiring (default pins)

| Signal | ESP32-C3 GPIO | H-bridge (3-pin, e.g. L298N/TB6612) | 2-pin (L9110S/DRV8833) |
|---|---|---|---|
| Direction A | GPIO 4 | IN3 | IN1 (PWM) |
| Direction B | GPIO 5 | IN4 | IN2 (PWM) |
| Speed | GPIO 6 | ENB (PWM, remove jumper cap) | — |
| IR sensor (optional) | GPIO 7 | sensor out (active LOW) | same |
| Status LED | GPIO 8 | — | — |

The web UI has a **Hardware Setup** modal that reconfigures all pins at runtime (`PINS:` command) and can copy the sketch to your clipboard. Avoid strapping pins GPIO 2/8/9 and the USB pins 18/19 when rewiring. Motor PWM runs at 500 Hz (8-bit) with a kick-start burst and a configurable ramp.

## Serial protocol (115200 baud, newline-terminated)

Commands, browser → board:

| Command | Effect |
|---|---|
| `START` / `STOP` | Run at target speed / ramp down and stop |
| `ESTOP` / `RESET` | Latched emergency stop (active brake) / clear it |
| `SPD:<0-100>` | Target speed % |
| `DIR:<FWD\|REV>` | Direction (with shoot-through dead-time) |
| `RAMP:<0-5000>` | 0→100% ramp time in ms |
| `TIMER:<ms>` | Run for N ms then auto-stop (`TIMER:0` cancels) |
| `BRAKE:<0\|1>` | Active brake vs. coast on stop |
| `MINPWM:<0-180>` | Minimum PWM floor to overcome belt friction |
| `PINS:<mode>,<in1>,<in2>,<ena>,<sensor>` | Reconfigure GPIOs (mode 2 or 3) |
| `STATUS`, `PING`, `RESET_COUNT` | Immediate telemetry / connection check / clear item counter |

Board → browser telemetry, 10× per second:

```json
{"type":"telemetry","run":true,"estop":false,"dir":"FWD","target":50.0,"actual":48.5,
 "pwm":180,"ramp":200,"timerRem":0,"items":12,"uptime":45,"pins":[3,4,5,6,7]}
```

JSON `ack`, `pong` and error messages are also emitted per command.

## Bridge HTTP API

| Endpoint | Description |
|---|---|
| `GET /api/ports` | Detected `/dev/ttyACM*` / `/dev/ttyUSB*` ports + connection state |
| `POST /api/connect` `{"port": "..."}` | Open a port (auto-detects if omitted) |
| `POST /api/disconnect` | Close the port |
| `POST /api/send` `{"cmd": "..."}` | Send one command over serial |
| `GET /api/stream` | SSE stream: `status` events (connect state) + `serial` events (raw lines from the board) |

The UI prefers this bridge and falls back to the browser Web Serial API (Chrome/Edge) if `server.py` is not running.

## Tests

All three suites run with no physical board attached.

```bash
# 1. Firmware logic: compiles the REAL .ino with stubbed Arduino API + fake clock,
#    drives commands and asserts PWM/direction/timer/E-stop behavior (17 checks)
g++ -std=c++17 -I tests/host_sim/arduino_shim -o /tmp/sim tests/host_sim/sim_main.cpp && /tmp/sim

# 2. Firmware real compile, ESP32 core 3.x (also verified on 2.x)
arduino-cli compile --fqbn esp32:esp32:esp32c3 esp32c3_conveyor

# 3. Bridge end-to-end: virtual serial pair + mock firmware over the real server/SSE/API (11 checks)
tests/run_virtual_board_test.sh      # requires socat
```

The virtual board test throws away the product files: it imports `server.py` as-is, points its port list at a socat PTY pair, runs a mock firmware speaking the sketch protocol, and asserts the full loop — `POST /api/send` in, SSE telemetry out.

## Troubleshooting

- **"No ESP32-C3 USB-C port found"** — board not plugged in / not on the list; check with `ls /dev/ttyACM*` and that your user is in the `dialout` group.
- **"Port open — Waiting for sketch..."** — the port opened but no telemetry arrived; flash the sketch, or pick a matching CDC setting (USB CDC On Boot: *Enabled*).
- **Belt stalls at low speed** — raise `MINPWM` (from the UI example: `135` default) until the belt creeps reliably.
- **Commands do nothing while E-STOP is on** — by design; release the latch first.

## Repository layout

```
├── server.py                    # local HTTP + serial bridge (port 8080)
├── index.html / app.js / styles.css   # web UI
├── esp32c3_conveyor/esp32c3_conveyor.ino   # ESP32-C3 firmware
├── tests/
│   ├── host_sim/                # compile & run the real .ino on the host
│   ├── mock_esp32.py            # virtual firmware for the bridge test
│   ├── test_bridge_e2e.py       # real server + SSE + API end-to-end
│   └── run_virtual_board_test.sh
└── docs/screenshot.png
```

MIT-style open source — do whatever you like with it.