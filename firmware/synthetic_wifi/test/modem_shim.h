#pragma once
/*
 * Just enough Arduino to run src/modem.h and src/modemctl.h on a computer, against a scripted fake
 * A7670C. Adapted from research/f-proofs/mshim/. Separate from arduino_shim.h on purpose: the
 * modem driver needs a fuller String, a serial port and GPIO, and nothing of LittleFS.
 *
 * Time is fake: delay() advances g_ms and calls g_tick (if set), so a test can make the modem
 * talk on its own (babble, late URCs). g_ms is 64-bit here; the firmware only ever looks at it
 * as uint32_t, so starting it near 2^32 exercises the millis() wrap.
 *
 * The modem: port.onLine gets every command line the box types (without CRLF), and answers with
 * port.reply(text, afterMs). port.sent keeps every line; port.data keeps the bytes sent after a
 * DOWNLOAD prompt, port.writes the size of each write(). GPIO writes land in g_pins with their time. Preferences is a map (g_nvs,
 * "namespace/key"), like arduino_shim.h. ESP.restart() only counts.
 */
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <functional>
#include <map>
#include <string>
#include <vector>

typedef uint8_t byte;
#define SERIAL_8N1 0
#define OUTPUT 1
#define INPUT 0
#define HIGH 1
#define LOW 0

static unsigned long g_ms = 0;
inline uint32_t millis() { return (uint32_t)g_ms; }   // 32 bits, as on the ESP32: it wraps
static std::function<void()> g_tick;
inline void delay(unsigned long ms) { g_ms += ms; if (g_tick) g_tick(); }

class String {
 public:
  std::string s;
  String() {}
  String(const char *c) : s(c ? c : "") {}
  String(const std::string &x) : s(x) {}
  explicit String(long v) : s(std::to_string(v)) {}
  explicit String(int v) : s(std::to_string(v)) {}
  unsigned int length() const { return (unsigned)s.size(); }
  const char *c_str() const { return s.c_str(); }
  int indexOf(const char *x, int from = 0) const { if (from < 0) from = 0; size_t p = s.find(x, from); return p == std::string::npos ? -1 : (int)p; }
  int indexOf(char c, int from = 0) const { if (from < 0) from = 0; size_t p = s.find(c, from); return p == std::string::npos ? -1 : (int)p; }
  String substring(int a) const { return a >= 0 && (size_t)a < s.size() ? String(s.substr(a)) : String(); }
  String substring(int a, int b) const { if (a > b) std::swap(a, b); if (a < 0) a = 0; if ((size_t)a >= s.size()) return String(); return String(s.substr(a, b - a)); }
  long toInt() const { return atol(s.c_str()); }
  char charAt(unsigned i) const { return i < s.size() ? s[i] : 0; }
  char operator[](unsigned i) const { return i < s.size() ? s[i] : 0; }
  void remove(unsigned i, unsigned n) { if (i < s.size()) s.erase(i, n); }
  bool operator==(const char *x) const { return s == x; }
  bool operator==(const String &x) const { return s == x.s; }
  String &operator+=(char c) { s += c; return *this; }
  String &operator+=(const char *x) { s += x; return *this; }
  String &operator+=(const String &x) { s += x.s; return *this; }
};
inline String operator+(const String &a, const String &b) { return String(a.s + b.s); }
inline String operator+(const String &a, const char *b) { return String(a.s + b); }
inline String operator+(const char *a, const String &b) { return String(std::string(a) + b.s); }

struct HardwareSerial {
  std::string line;                                   // what the box is typing
  std::deque<std::pair<unsigned long, char>> rx;      // (time it arrives, byte)
  std::function<void(const std::string &)> onLine;    // the fake modem
  std::vector<std::string> sent;                      // every command line, in order
  std::string data;                                   // bytes sent after DOWNLOAD
  std::vector<size_t> writes;                         // the size of every write() call, in order
  size_t dataLeft = 0;
  std::function<void()> onDataDone;
  void begin(unsigned long, int, int, int) {}
  void reply(const std::string &txt, unsigned long after = 10) { unsigned long t = g_ms + after; for (char c : txt) rx.push_back({t, c}); }
  int available() { return !rx.empty() && rx.front().first <= g_ms ? 1 : 0; }
  int read() { if (!available()) return -1; char c = rx.front().second; rx.pop_front(); return (uint8_t)c; }
  void feed(const char *p, size_t n) {
    for (size_t i = 0; i < n; i++) {
      if (dataLeft) { data += p[i]; if (--dataLeft == 0 && onDataDone) onDataDone(); continue; }
      line += p[i];
      if (line.size() >= 2 && line.compare(line.size() - 2, 2, "\r\n") == 0) {
        std::string l = line.substr(0, line.size() - 2);
        line.clear();
        sent.push_back(l);
        if (onLine) onLine(l);
      }
    }
  }
  size_t print(const char *x) { feed(x, strlen(x)); return strlen(x); }
  size_t print(const String &x) { feed(x.c_str(), x.length()); return x.length(); }
  size_t write(const uint8_t *p, size_t n) { writes.push_back(n); feed((const char *)p, n); return n; }
  void flush() {}
  void reset() { line.clear(); rx.clear(); sent.clear(); data.clear(); writes.clear(); dataLeft = 0; onDataDone = nullptr; }
};

struct PinEv { unsigned long t; int pin; int level; };
static std::vector<PinEv> g_pins;
inline void pinMode(int, int) {}
inline void digitalWrite(int pin, int level) { g_pins.push_back({g_ms, pin, level}); }

struct SerialShim { void printf(const char *, ...) {} void println(const char * = "") {} };
static SerialShim Serial;

struct EspShim { int restarts = 0; void restart() { restarts++; } };
static EspShim ESP;

static std::map<std::string, std::string> g_nvs;
class Preferences {
 public:
  bool begin(const char *ns, bool readOnly = false) {
    if (!ns || !*ns || strlen(ns) > 15) return false;
    if (readOnly) {                                         // real NVS: read-only open of an empty namespace fails
      std::string pre = std::string(ns) + "/";
      auto it = g_nvs.lower_bound(pre);
      if (it == g_nvs.end() || it->first.compare(0, pre.size(), pre) != 0) return false;
    }
    ns_ = ns; open_ = true;
    return true;
  }
  void end() { open_ = false; }
  bool isKey(const char *k) { return open_ && g_nvs.count(ns_ + "/" + k); }
  String getString(const char *k, const String &def = String()) { return isKey(k) ? String(g_nvs[ns_ + "/" + k]) : def; }

 private:
  std::string ns_;
  bool open_ = false;
};
