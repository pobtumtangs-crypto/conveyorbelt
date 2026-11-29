#!/bin/bash
# Virtual board integration test — no physical ESP32-C3 required.
#
# Creates a socat PTY pair, runs a mock firmware (tests/mock_esp32.py) speaking
# the sketch's serial protocol on one end, and drives the REAL server + SSE
# bridge (tests/test_bridge_e2e.py) on the other end.
#
# Requirements: socat, python3
set -u
cd "$(dirname "$0")"

pkill -f "mock_esp32.py" 2>/dev/null; pkill -f "socat.*pty,raw" 2>/dev/null
sleep 0.5

# 1. Virtual serial pair
socat -d -d pty,raw,echo=0 pty,raw,echo=0 > /tmp/conveyor_socat.log 2>&1 &
SOCAT_PID=$!
sleep 1
mapfile -t PTYS < <(grep -oE '/dev/pts/[0-9]+' /tmp/conveyor_socat.log | sort -u)
PTY_A="${PTYS[0]}"; PTY_B="${PTYS[1]}"
echo "virtual serial pair: $PTY_A <-> $PTY_B"

# 2. Mock firmware on PTY_B
python3 mock_esp32.py "$PTY_B" > /tmp/conveyor_mock.log 2>&1 &
MOCK_PID=$!
sleep 1
if ! kill -0 "$MOCK_PID" 2>/dev/null; then
  echo "mock firmware died:"; cat /tmp/conveyor_mock.log
  kill $SOCAT_PID 2>/dev/null; exit 1
fi

# 3. Bridge + API + SSE end-to-end test against the real server module
python3 test_bridge_e2e.py "$PTY_A"
STATUS=$?

kill $MOCK_PID $SOCAT_PID 2>/dev/null
echo "--- mock log ---"; cat /tmp/conveyor_mock.log
exit $STATUS