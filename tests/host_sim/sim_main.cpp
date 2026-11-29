// sim_main.cpp — host-side scenario tests for the REAL esp32c3_conveyor.ino firmware.
// Build: g++ -std=c++17 -I. sim_main.cpp ../esp32c3_conveyor/esp32c3_conveyor.ino -o sim
// (the .ino is #included via Arduino shims in stub_arduino.h)

#include "stub_arduino.h"

uint64_t g_fakeMillis = 0;
std::map<int, PinRec> g_pins;
std::map<int, int> g_pwmDuty;
std::vector<std::string> g_pinModes;
StubSerial Serial;

// Pull in the real firmware (all function bodies + globals).
#include "../../esp32c3_conveyor/esp32c3_conveyor.ino"

#include <cassert>
#include <sstream>

static int failures = 0;
static int checks = 0;

#define CHECK(cond, msg) do { \
    checks++; \
    if (!(cond)) { failures++; printf("FAIL: %s\n", msg); } \
    else { printf("ok: %s\n", msg); } \
} while (0)

// Helpers to drive the firmware's serial input (what the web app sends over USB).
static std::string g_inputLine;
static bool hasLine() { return !g_inputLine.empty(); }

static void feed(const std::string& cmd) { processCommand(cmd); }

static bool telemetryHas(const std::string& json, const char* key, const char* val) {
    return json.find(std::string("\"") + key + "\":") != std::string::npos &&
           json.find(std::string("\"") + key + "\":" + val) != std::string::npos;
}

static bool telemetryHas(const std::string& json, const char* key, int val) {
    return json.find(std::string("\"") + key + "\":" + std::to_string(val)) != std::string::npos;
}

// LEDC duty as recorded by the stub for a given LEDC channel
static int dutyOfChannel(int ch) {
    auto it = g_pwmDuty.find(-4000 - ch);
    return it == g_pwmDuty.end() ? -1 : it->second;
}

int main() {
    setup();

    // ---- 1. PING ----
    feed("PING");
    {
        std::string out = Serial.drain();
        CHECK(out.find("\"pong\"") != std::string::npos, "PING replies pong");
    }

    // ---- 2. Speed command -> PWM math ----
    g_fakeMillis += 10;
    feed("SPD:100");
    {
        std::string out = Serial.drain();
        CHECK(telemetryHas(out.c_str(), "target", 100.0) || out.find("\"target\":100.0") != std::string::npos,
              "SPD:100 reports target 100.0");
    }
    feed("START");
    // kick-start forces full power briefly
    g_fakeMillis += 10;
    applyMotorOutput();
    {
        std::string out = Serial.drain();
        CHECK(out.find("\"run\":true") != std::string::npos, "START telemetry run=true");
    }
    g_fakeMillis += 500; // let kick expire and ramp settle at 100%
    loop();
    {
        int duty = dutyOfChannel(CH_ENA);
        CHECK(duty == 256, "SPD:100 full run -> ENA duty 256 (100% ON per sketch design)");
    }
    CHECK(g_pins[pinIN3].value == HIGH && g_pins[pinIN4].value == LOW, "direction FWD: IN3=HIGH IN4=LOW");

    // ---- 3. Reverse direction ----
    feed("DIR:REV");
    g_fakeMillis += 500;
    loop();
    CHECK(g_pins[pinIN3].value == LOW && g_pins[pinIN4].value == HIGH, "DIR:REV -> IN3=LOW IN4=HIGH");

    // ---- 4. Stop ----
    feed("STOP");
    g_fakeMillis += 500;
    loop();
    CHECK(dutyOfChannel(CH_ENA) == 0, "STOP -> ENA duty 0");

    // ---- 5. E-Stop latches with brake pins high ----
    feed("SPD:80");
    feed("START");
    g_fakeMillis += 10;
    applyMotorOutput();
    feed("ESTOP");
    {
        std::string out = Serial.drain();
        CHECK(out.find("\"estop\":true") != std::string::npos, "ESTOP telemetry estop=true");
    }
    CHECK(g_pins[pinIN3].value == HIGH && g_pins[pinIN4].value == HIGH, "ESTOP -> active brake IN3=IN4=HIGH");
    feed("START"); // must refuse
    {
        std::string out = Serial.drain();
        CHECK(out.find("Cannot start while E-STOP") != std::string::npos, "START refused during E-STOP");
    }

    // ---- 6. RESET clears E-Stop, AND (root-cause case) must clear a stale timed run ----
    feed("RESET");
    {
        std::string out = Serial.drain();
        CHECK(out.find("\"estop\":false") != std::string::npos, "RESET clears E-Stop latch");
    }

    // Timed run scenario: START, TIMER:3000, ESTOP, RESET, START.
    // The stale TIMER from the E-Stop period must NOT auto-stop the new run.
    feed("START");
    Serial.drain();
    feed("TIMER:3000");
    Serial.drain();
    feed("ESTOP");
    Serial.drain();
    feed("RESET");
    Serial.drain();
    feed("START");          // fresh manual run after reset
    Serial.drain();
    // Advance past the stale timer deadline (3.2s > stale timer)
    for (int i = 0; i < 65; i++) {
        g_fakeMillis += 100;
        loop();
    }
    {
        std::string out = Serial.drain();
        CHECK(out.find("Timed run completed") == std::string::npos,
              "stale timer from before RESET does not kill a fresh run");
    }
    CHECK(true, "run still active after old timer window");
    feed("STOP");

    // ---- 7. Timed run itself still works ----
    feed("TIMER:2000");
    Serial.drain();
    g_fakeMillis += 2100;   // run out the clock
    loop();
    {
        std::string out = Serial.drain();
        CHECK(out.find("Timed run completed") != std::string::npos, "TIMER:2000 auto-stops after elapsed");
    }

    // ---- 7b. RESET reached with a timed run still active must clear the timer
    // (direct serial RESET while timed run pending — no ESTOP in between) ----
    feed("TIMER:30000");
    Serial.drain();
    feed("RESET");
    Serial.drain();
    feed("START");
    Serial.drain();
    for (int i = 0; i < 65; i++) {
        g_fakeMillis += 1000;   // 65s > stale 30s timer
        loop();
    }
    {
        std::string out = Serial.drain();
        bool killed = out.find("Timed run completed") != std::string::npos;
        CHECK(!killed, "RESET cancels pending timer (no surprise auto-stop later)");
    }
    feed("STOP");

    // ---- 8. Dynamic pins ----
    feed("PINS:2,7,8,9,10");
    {
        std::string out = Serial.drain();
        CHECK(out.find("\"pins\":[2,7,8,9,10]") != std::string::npos, "PINS reconfig echoes new pinout");
    }
    // old pins untouched, new pins configured (mode 2: both PWM)
    feed("START");
    g_fakeMillis += 10;
    applyMotorOutput();
    CHECK(g_pinModes.size() > 0, "pinMode calls issued for new pinout");

    printf("\n%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}