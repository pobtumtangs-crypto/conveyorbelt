// stub_arduino.h — Host-side Arduino API stubs for testing esp32c3_conveyor.ino
// Provides a controllable fake millis() clock and records all pin/PWM writes.
#ifndef STUB_ARDUINO_H
#define STUB_ARDUINO_H

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cctype>
#include <cstdlib>
#include <string>
#include <algorithm>
#include <map>
#include <vector>

using std::min;
using std::max;

// ---- Fake clock (test advances time manually) ----
extern uint64_t g_fakeMillis;
inline uint64_t millis() { return g_fakeMillis; }
inline void delay(unsigned long ms) { g_fakeMillis += ms; }

// ---- Hardware stubs ----
enum { LOW = 0, HIGH = 1, INPUT_PULLUP = 2, OUTPUT = 3, CHANGE = 2, FALLING = 2, RISING = 3 };
struct PinRec { int value; };
extern std::map<int, PinRec> g_pins;          // pin -> digital level
extern std::map<int, int>  g_pwmDuty;         // slot -> PWM duty (slots keyed to avoid clashing with pins)
extern std::vector<std::string> g_pinModes;

inline void pinMode(int p, int m) { g_pinModes.push_back(std::to_string(p) + ":" + std::to_string(m)); }
inline void digitalWrite(int p, int v) { g_pins[p] = {v}; }
inline void analogWrite(int p, int v) { g_pwmDuty[p] = v; }

// LEDC API — v2.x names, which force the sketch's v2 code path
inline void ledcSetup(int ch, int freq, int res) { g_pwmDuty[-1000 - ch] = freq; }
inline void ledcAttachPin(int p, int ch) { g_pwmDuty[-2000 - ch] = p; }
inline void ledcDetachPin(int p) { g_pwmDuty[-3000 - p] = -1; }
inline void ledcWrite(int ch, int duty) { g_pwmDuty[-4000 - ch] = duty; }

inline int constrain(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }
inline float constrain(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }
inline int digitalPinToInterrupt(int p) { return p; }
inline void attachInterrupt(int, void (*)(), int) {}
inline void detachInterrupt(int) {}

// ---- Minimal Arduino String ----
class String {
public:
    std::string s;
    String() {}
    String(const char* c) : s(c) {}
    String(const std::string& c) : s(c) {}
    String(int v) : s(std::to_string(v)) {}
    String(float v, int digits = 2) {
        char t[40]; snprintf(t, sizeof t, "%.*f", digits, v); s = t;
    }
    String(const String& o) : s(o.s) {}
    size_t length() const { return s.size(); }
    void trim() {
        size_t a = s.find_first_not_of(" \t\r\n");
        size_t b = s.find_last_not_of(" \t\r\n");
        s = (a == std::string::npos) ? "" : s.substr(a, b - a + 1);
    }
    void toUpperCase() { for (auto& c : s) c = toupper((unsigned char)c); }
    bool startsWith(const String& p) const { return s.rfind(p.s, 0) == 0; }
    int indexOf(char c) const { auto p = s.find(c); return p == std::string::npos ? -1 : (int)p; }
    String substring(int from) const { return String(s.substr(from).c_str()); }
    String substring(int from, int to) const { return String(s.substr(from, to - from).c_str()); }
    float toFloat() const { return strtof(s.c_str(), nullptr); }
    int toInt() const { return atoi(s.c_str()); }
    const char* c_str() const { return s.c_str(); }
    String& operator=(const char* c) { s = c; return *this; }
    String& operator+=(char c) { s += c; return *this; }
    String& operator+=(const char* c) { s += c; return *this; }
    bool operator==(const char* c) const { return s == c; }
    bool operator==(const String& o) const { return s == o.s; }
};

// ---- Serial stub: captures all output lines ----
class StubSerial {
public:
    void begin(long) {}
    int available() { return 0; }   // commands are injected via processCommand() directly
    int read() { return -1; }
    void print(const char* s) { buf_ += s; }
    void print(int v) { buf_ += std::to_string(v); }
    void print(unsigned long v) { buf_ += std::to_string(v); }
    void print(float v, int digits = 2) { char t[40]; snprintf(t, sizeof t, "%.*f", digits, v); buf_ += t; }
    void print(const String& v) { buf_ += v.s; }
    void println(const char* s) { buf_ += s; buf_ += "\n"; }
    void println() { buf_ += "\n"; }
    std::string drain() { std::string o = buf_; buf_.clear(); return o; }
private:
    std::string buf_;
};
extern StubSerial Serial;

// ---- ESP32 core-version macros: force the v2.x branch ----
#define ESP_ARDUINO_VERSION 20100
#define ESP_ARDUINO_VERSION_VAL(a,b,c) ((a)*10000+(b)*100+(c))

#define IRAM_ATTR
#define PROGMEM

#endif // STUB_ARDUINO_H