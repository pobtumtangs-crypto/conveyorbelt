/*
 * ============================================================================
 * ESP32-C3 Conveyor Belt Controller — USB-C Web Serial Firmware
 * ============================================================================
 * Board: ESP32-C3 Dev Module / SuperMini / XIAO ESP32C3
 * Arduino IDE Settings:
 *   - Board: "ESP32C3 Dev Module" (or your specific ESP32-C3 board)
 *   - USB CDC On Boot: "Enabled"  <-- IMPORTANT for USB-C Serial!
 *   - Upload Speed: 115200 or 921600
 *
 * Compatible with both Arduino-ESP32 Core v2.x and v3.x+
 *
 * Supported H-Bridge Drivers:
 *   - 3-Pin Mode (L298N, TB6612FNG): ENA (PWM), IN1 (Dir), IN2 (Dir)
 *   - 2-Pin Mode (L9110S, DRV8833, MX1508): IN1 (PWM), IN2 (PWM)
 *
 * Serial Protocol (115200 baud, newline '\n' terminated):
 *   Commands from Web App -> ESP32-C3:
 *     START              - Start motor at current target speed
 *     STOP               - Normal ramp-down stop (coast/soft stop)
 *     ESTOP              - Immediate emergency stop (active brake + latch)
 *     RESET              - Clear E-STOP latch
 *     SPD:<0-100>        - Set target speed percentage (0 to 100%)
 *     DIR:<FWD|REV>      - Set belt direction (with safe transition)
 *     RAMP:<0-5000>      - Set acceleration ramp time in ms (0 = instant)
 *     TIMER:<ms>         - Run for <ms> milliseconds then auto-stop (0 = cancel)
 *     BRAKE:<0|1>        - Enable/disable active H-bridge braking on stop
 *     MINPWM:<0-180>     - Minimum PWM duty (0-255) to overcome motor stall (max safe 180)
 *     PINS:<mode>,<in1>,<in2>,<ena>,<sensor> - Reconfigure GPIO pins dynamically
 *     STATUS             - Request immediate telemetry JSON packet
 *     PING               - Connection check (replies PONG)
 * ============================================================================
 */

#include <Arduino.h>

// Ensure USB-C Serial works regardless of Arduino IDE "USB CDC On Boot" setting
#if defined(ARDUINO_USB_CDC_ON_BOOT) && ARDUINO_USB_CDC_ON_BOOT == 1
  #define USB_PORT Serial
#elif defined(SOC_USB_SERIAL_JTAG_SUPPORTED)
  #include "HWCDC.h"
  HWCDC USBSerialPort;
  #define USB_PORT USBSerialPort
#else
  #define USB_PORT Serial
#endif

// ===================== DEFAULT GPIO PIN CONFIGURATION =======================
// Safe default pins for ESP32-C3 (avoiding strapping pins GPIO 2, 8, 9 & USB 18, 19)
int pinIN3    = 4;   // L298N IN3
int pinIN4    = 5;   // L298N IN4
int pinENB    = 6;   // L298N ENB (PWM speed, remove jumper cap)
int pinSensor = 7;   // Optional IR / Optical obstacle sensor (active LOW)
int pinLED    = 8;   // Onboard status LED (GPIO 8 on ESP32-C3 SuperMini, inverted)

// Driver Mode: 3 = 3-Pin (ENA + IN1 + IN2, e.g. L298N/TB6612)
//              2 = 2-Pin (IN1 PWM + IN2 PWM, e.g. L9110S/DRV8833)
int driverMode = 3;

// PWM Settings
const int PWM_FREQ = 500;      // 500 Hz: ideal for L298N BJT H-bridge (avoids 20 kHz switching power loss)
const int PWM_RES  = 8;        // 8-bit resolution (0 - 255)
const int CH_ENA   = 0;        // LEDC channel for ENA (v2.x)
const int CH_IN1   = 1;        // LEDC channel for IN1 (v2.x)
const int CH_IN2   = 2;        // LEDC channel for IN2 (v2.x)

// ===================== CONVEYOR STATE VARIABLES =============================
bool isRunning      = false;
bool isEStopped     = false;
bool dirForward     = true;    // true = FORWARD, false = REVERSE
bool activeBrake    = true;    // true = short brake on E-Stop, false = coast

float targetSpeedPct  = 50.0f; // 0.0 to 100.0 %
float currentSpeedPct = 0.0f;  // Ramped actual speed 0.0 to 100.0 %
int   minPwmFloor     = 135;   // Minimum PWM (out of 255) when speed > 0% to overcome belt friction
const unsigned long KICK_START_MS = 350; // Full-power burst when starting from standstill
unsigned long kickUntilMs = 0;
unsigned long rampTimeMs = 200; // Time in ms to ramp from 0% to 100%

int  lastAppliedPwm   = -1;
bool lastAppliedDir   = true;
bool lastAppliedEStop = false;

// Timed Run State
bool timerActive = false;
unsigned long timerStartMs = 0;
unsigned long timerDurationMs = 0;

// Optical Sensor / Item Counter
volatile unsigned long itemCount = 0;
volatile unsigned long lastSensorTriggerMs = 0;

// Loop Timing
unsigned long lastUpdateMs    = 0;
unsigned long lastTelemetryMs = 0;
const unsigned long TELEMETRY_INTERVAL_MS = 100; // 10 Hz live updates to web UI

String serialBuffer = "";

// ===================== ESP32 CORE v2 / v3 PWM ABSTRACTION ===================
void pwmAttach(int pin, int channel) {
#if ESP_ARDUINO_VERSION >= ESP_ARDUINO_VERSION_VAL(3, 0, 0)
  ledcAttach(pin, PWM_FREQ, PWM_RES);
#else
  ledcSetup(channel, PWM_FREQ, PWM_RES);
  ledcAttachPin(pin, channel);
#endif
}

void pwmDetach(int pin) {
#if ESP_ARDUINO_VERSION >= ESP_ARDUINO_VERSION_VAL(3, 0, 0)
  ledcDetach(pin);
#else
  ledcDetachPin(pin);
#endif
}

void pwmWritePin(int pin, int channel, int duty) {
  duty = constrain(duty, 0, 255);
  if (duty >= 255) duty = (1 << PWM_RES); // 256 = truly 100% ON (255 is only 99.6%)
#if ESP_ARDUINO_VERSION >= ESP_ARDUINO_VERSION_VAL(3, 0, 0)
  ledcWrite(pin, duty);
#else
  ledcWrite(channel, duty);
#endif
}

// ===================== SENSOR INTERRUPT =====================================
void IRAM_ATTR onSensorTrigger() {
  unsigned long now = millis();
  if (now - lastSensorTriggerMs > 150) { // 150ms debounce
    itemCount++;
    lastSensorTriggerMs = now;
  }
}

// ===================== HARDWARE SETUP =======================================
void setupMotorPins() {
  lastAppliedPwm = -1;
  if (driverMode == 3) {
    pinMode(pinIN3, OUTPUT);
    pinMode(pinIN4, OUTPUT);
    digitalWrite(pinIN3, LOW);
    digitalWrite(pinIN4, LOW);
    pwmAttach(pinENB, CH_ENA);
    pwmWritePin(pinENB, CH_ENA, 0);
  } else {
    pwmAttach(pinIN3, CH_IN1);
    pwmAttach(pinIN4, CH_IN2);
    pwmWritePin(pinIN3, CH_IN1, 0);
    pwmWritePin(pinIN4, CH_IN2, 0);
  }

  if (pinSensor >= 0) {
    pinMode(pinSensor, INPUT_PULLUP);
    attachInterrupt(digitalPinToInterrupt(pinSensor), onSensorTrigger, FALLING);
  }
}

void detachMotorPins() {
  lastAppliedPwm = -1;
  if (driverMode == 3) {
    pwmDetach(pinENB);
    digitalWrite(pinIN3, LOW);
    digitalWrite(pinIN4, LOW);
  } else {
    pwmDetach(pinIN3);
    pwmDetach(pinIN4);
  }
  if (pinSensor >= 0) {
    detachInterrupt(digitalPinToInterrupt(pinSensor));
  }
}

// Convert 0-100% speed into 0-255 PWM duty with deadzone compensation
int speedPctToPwm(float pct) {
  if (pct <= 0.2f) return 0;
  if (pct >= 99.8f) return 255;
  int raw = (int)(minPwmFloor + (pct / 100.0f) * (255 - minPwmFloor));
  return constrain(raw, 0, 255);
}

int getEffectivePwm() {
  if (isEStopped) return 0;
  int duty = speedPctToPwm(currentSpeedPct);
  if (duty > 0 && millis() < kickUntilMs) return 255;
  return duty;
}

// Apply current state to H-Bridge pins (only writes hardware when state changes)
void applyMotorOutput() {
  int pwmDuty = getEffectivePwm();

  if (pwmDuty == lastAppliedPwm && dirForward == lastAppliedDir && isEStopped == lastAppliedEStop) {
    return;
  }
  lastAppliedPwm   = pwmDuty;
  lastAppliedDir   = dirForward;
  lastAppliedEStop = isEStopped;

  if (isEStopped) {
    if (driverMode == 3) {
      // Active short brake (IN1=HIGH, IN2=HIGH) or coast (IN1=LOW, IN2=LOW)
      digitalWrite(pinIN3, activeBrake ? HIGH : LOW);
      digitalWrite(pinIN4, activeBrake ? HIGH : LOW);
      pwmWritePin(pinENB, CH_ENA, activeBrake ? 255 : 0);
    } else {
      pwmWritePin(pinIN3, CH_IN1, activeBrake ? 255 : 0);
      pwmWritePin(pinIN4, CH_IN2, activeBrake ? 255 : 0);
    }
    return;
  }

  if (pwmDuty == 0) {
    if (driverMode == 3) {
      digitalWrite(pinIN3, LOW);
      digitalWrite(pinIN4, LOW);
      pwmWritePin(pinENB, CH_ENA, 0);
    } else {
      pwmWritePin(pinIN3, CH_IN1, 0);
      pwmWritePin(pinIN4, CH_IN2, 0);
    }
    return;
  }

  if (driverMode == 3) {
    digitalWrite(pinIN3, dirForward ? HIGH : LOW);
    digitalWrite(pinIN4, dirForward ? LOW  : HIGH);
    pwmWritePin(pinENB, CH_ENA, pwmDuty);
  } else {
    if (dirForward) {
      pwmWritePin(pinIN3, CH_IN1, pwmDuty);
      pwmWritePin(pinIN4, CH_IN2, 0);
    } else {
      pwmWritePin(pinIN3, CH_IN1, 0);
      pwmWritePin(pinIN4, CH_IN2, pwmDuty);
    }
  }
}

// ===================== TELEMETRY OUTPUT =====================================
void sendTelemetry() {
  int pwmDuty = getEffectivePwm();
  unsigned long remMs = 0;
  if (timerActive && isRunning) {
    unsigned long elapsed = millis() - timerStartMs;
    remMs = (elapsed < timerDurationMs) ? (timerDurationMs - elapsed) : 0;
  }

  USB_PORT.print("{\"type\":\"telemetry\"");
  USB_PORT.print(",\"run\":");       USB_PORT.print(isRunning ? "true" : "false");
  USB_PORT.print(",\"estop\":");     USB_PORT.print(isEStopped ? "true" : "false");
  USB_PORT.print(",\"dir\":\"");     USB_PORT.print(dirForward ? "FWD" : "REV"); USB_PORT.print("\"");
  USB_PORT.print(",\"target\":");    USB_PORT.print(targetSpeedPct, 1);
  USB_PORT.print(",\"actual\":");    USB_PORT.print(currentSpeedPct, 1);
  USB_PORT.print(",\"pwm\":");       USB_PORT.print(pwmDuty);
  USB_PORT.print(",\"ramp\":");      USB_PORT.print(rampTimeMs);
  USB_PORT.print(",\"timerRem\":");  USB_PORT.print(remMs);
  USB_PORT.print(",\"items\":");     USB_PORT.print(itemCount);
  USB_PORT.print(",\"uptime\":");    USB_PORT.print(millis() / 1000);
  USB_PORT.print(",\"pins\":[");
  USB_PORT.print(driverMode); USB_PORT.print(",");
  USB_PORT.print(pinIN3);     USB_PORT.print(",");
  USB_PORT.print(pinIN4);     USB_PORT.print(",");
  USB_PORT.print(pinENB);     USB_PORT.print(",");
  USB_PORT.print(pinSensor);
  USB_PORT.println("]}");
}

void sendAck(const char* cmd, const char* msg) {
  USB_PORT.print("{\"type\":\"ack\",\"cmd\":\"");
  USB_PORT.print(cmd);
  USB_PORT.print("\",\"msg\":\"");
  USB_PORT.print(msg);
  USB_PORT.println("\"}");
}

// ===================== COMMAND PARSER =======================================
void processCommand(String line) {
  line.trim();
  if (line.length() == 0) return;

  String upper = line;
  upper.toUpperCase();

  if (upper == "PING") {
    USB_PORT.println("{\"type\":\"pong\",\"board\":\"ESP32-C3\"}");
    return;
  }

  if (upper == "STATUS") {
    sendTelemetry();
    return;
  }

  if (upper == "ESTOP") {
    isEStopped = true;
    isRunning = false;
    timerActive = false;
    currentSpeedPct = 0.0f;
    applyMotorOutput();
    sendAck("ESTOP", "Emergency stop latched");
    sendTelemetry();
    return;
  }

  if (upper == "RESET") {
    isEStopped = false;
    isRunning = false;
    timerActive = false;   // also cancel any pending timed run, or it auto-stops the next START
    currentSpeedPct = 0.0f;
    applyMotorOutput();
    sendAck("RESET", "E-Stop cleared");
    sendTelemetry();
    return;
  }

  if (upper == "START") {
    if (!isEStopped) {
      if (!isRunning && currentSpeedPct < 1.0f) kickUntilMs = millis() + KICK_START_MS;
      isRunning = true;
      sendAck("START", "Conveyor started");
    } else {
      sendAck("ERROR", "Cannot start while E-STOP is active");
    }
    sendTelemetry();
    return;
  }

  if (upper == "STOP") {
    isRunning = false;
    timerActive = false;
    sendAck("STOP", "Conveyor stopping");
    sendTelemetry();
    return;
  }

  if (upper == "RESET_COUNT") {
    itemCount = 0;
    sendAck("RESET_COUNT", "Item counter reset to 0");
    sendTelemetry();
    return;
  }

  if (upper.startsWith("SPD:")) {
    float val = line.substring(4).toFloat();
    targetSpeedPct = constrain(val, 0.0f, 100.0f);
    sendTelemetry();
    return;
  }

  if (upper.startsWith("DIR:")) {
    String d = upper.substring(4);
    bool newDir = (d == "FWD" || d == "1" || d == "FORWARD");
    if (newDir != dirForward) {
      // Safe reversal: reset currentSpeedPct to 0 so it ramps smoothly in new direction
      currentSpeedPct = 0.0f;
      applyMotorOutput();
      delay(40); // Brief dead-time to protect H-Bridge FETs
      dirForward = newDir;
    }
    sendAck("DIR", dirForward ? "Direction set to FORWARD" : "Direction set to REVERSE");
    sendTelemetry();
    return;
  }

  if (upper.startsWith("RAMP:")) {
    long val = line.substring(5).toInt();
    rampTimeMs = constrain(val, 0, 10000);
    sendAck("RAMP", "Ramp time updated");
    sendTelemetry();
    return;
  }

  if (upper.startsWith("MINPWM:")) {
    int val = line.substring(7).toInt();
    minPwmFloor = constrain(val, 0, 180);
    sendAck("MINPWM", "Minimum PWM floor updated");
    sendTelemetry();
    return;
  }

  if (upper.startsWith("BRAKE:")) {
    int val = line.substring(6).toInt();
    activeBrake = (val != 0);
    sendAck("BRAKE", activeBrake ? "Active brake enabled" : "Coast stop enabled");
    return;
  }

  if (upper.startsWith("TIMER:")) {
    long ms = line.substring(6).toInt();
    if (ms > 0 && !isEStopped) {
      if (!isRunning && currentSpeedPct < 1.0f) kickUntilMs = millis() + KICK_START_MS;
      timerDurationMs = (unsigned long)ms;
      timerStartMs = millis();
      timerActive = true;
      isRunning = true;
      sendAck("TIMER", "Timed run started");
    } else {
      timerActive = false;
      isRunning = false;
      sendAck("TIMER", "Timer cancelled");
    }
    sendTelemetry();
    return;
  }

  // Dynamic pin config: PINS:3,4,5,6,7
  if (upper.startsWith("PINS:")) {
    String args = line.substring(5);
    int vals[5] = {driverMode, pinIN3, pinIN4, pinENB, pinSensor};
    int idx = 0;
    while (args.length() > 0 && idx < 5) {
      int comma = args.indexOf(',');
      if (comma == -1) {
        vals[idx++] = args.toInt();
        break;
      } else {
        vals[idx++] = args.substring(0, comma).toInt();
        args = args.substring(comma + 1);
      }
    }
    int newMode = (vals[0] == 2) ? 2 : 3;
    if (newMode != driverMode || vals[1] != pinIN3 || vals[2] != pinIN4 || vals[3] != pinENB || vals[4] != pinSensor) {
      isRunning = false;
      currentSpeedPct = 0.0f;
      detachMotorPins();
      driverMode = newMode;
      pinIN3     = vals[1];
      pinIN4     = vals[2];
      pinENB     = vals[3];
      pinSensor  = vals[4];
      setupMotorPins();
    }
    sendAck("PINS", "GPIO pin configuration updated");
    sendTelemetry();
    return;
  }

  sendAck("UNKNOWN", line.c_str());
}

// ===================== MAIN ARDUINO SETUP & LOOP ============================
void setup() {
  USB_PORT.begin(115200);
  pinMode(pinLED, OUTPUT);
  digitalWrite(pinLED, HIGH); // Off on active-low LED

  setupMotorPins();
  applyMotorOutput();

  lastUpdateMs = millis();
  lastTelemetryMs = millis();
}

void loop() {
  // 1. Read incoming USB-C Serial commands
  while (USB_PORT.available() > 0) {
    char c = (char)USB_PORT.read();
    if (c == '\n' || c == '\r') {
      if (serialBuffer.length() > 0) {
        processCommand(serialBuffer);
        serialBuffer = "";
      }
    } else if (serialBuffer.length() < 128) {
      serialBuffer += c;
    }
  }

  unsigned long now = millis();
  unsigned long dt  = now - lastUpdateMs;

  // 2. Check Timed Run expiration
  if (timerActive && isRunning) {
    if (now - timerStartMs >= timerDurationMs) {
      timerActive = false;
      isRunning = false;
      sendAck("TIMER_DONE", "Timed run completed");
    }
  }

  // 3. Smooth Speed Ramping (runs every 10ms)
  if (dt >= 10) {
    lastUpdateMs = now;

    if (isEStopped) {
      currentSpeedPct = 0.0f;
    } else {
      float goal = isRunning ? targetSpeedPct : 0.0f;
      if (rampTimeMs == 0) {
        currentSpeedPct = goal;
      } else {
        float maxStep = (100.0f * (float)dt) / (float)rampTimeMs;
        if (currentSpeedPct < goal) {
          currentSpeedPct = min(goal, currentSpeedPct + maxStep);
        } else if (currentSpeedPct > goal) {
          currentSpeedPct = max(goal, currentSpeedPct - maxStep);
        }
      }
    }

    applyMotorOutput();

    // Blink onboard LED when running
    if (isEStopped) {
      digitalWrite(pinLED, (now / 150) % 2); // Fast hazard blink
    } else if (isRunning) {
      digitalWrite(pinLED, LOW);             // Solid ON
    } else {
      digitalWrite(pinLED, HIGH);            // OFF
    }
  }

  // 4. Periodic Telemetry Broadcast (10 Hz)
  if (now - lastTelemetryMs >= TELEMETRY_INTERVAL_MS) {
    lastTelemetryMs = now;
    sendTelemetry();
  }
}
