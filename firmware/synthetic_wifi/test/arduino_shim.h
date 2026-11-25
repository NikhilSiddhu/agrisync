#pragma once
/*
 * Just enough of Arduino, LittleFS and Preferences (NVS) to run the src/
 * headers on a computer.
 *
 * The filesystem lives in memory and counts space the way LittleFS does on
 * the board's 1.4 MB partition: whole 4 KB blocks, two of them for its own
 * metadata, so the queue's "flash is short" paths can be exercised.
 *
 * Power cuts: set g_fs.cutAfterOps = n and the (n+1)-th change to flash or NVS
 * (open for write, write, remove, rename, mkdir, NVS put/remove) throws
 * PowerCut instead. A cut write first stores a prefix of 0..all of its bytes,
 * as a torn write; the other changes are cut before they happen.
 *
 * fsLock()/fsUnlock() are the firmware's filesystem mutex. Here they do
 * nothing, except that with g_fsCheckLock set every filesystem call made
 * without the lock held, a nested fsLock() (the firmware's mutex is not
 * recursive) or an unbalanced fsUnlock() adds one to g_fsLockViolations.
 */
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

class String {
 public:
  std::string s;
  String() {}
  String(const char *c) : s(c ? c : "") {}
  String(const std::string &x) : s(x) {}
  unsigned int length() const { return (unsigned int)s.size(); }
  const char *c_str() const { return s.c_str(); }
  void trim() {
    size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
    s = (a == std::string::npos) ? "" : s.substr(a, b - a + 1);
  }
  bool endsWith(const char *x) const {
    size_t n = strlen(x);
    return s.size() >= n && s.compare(s.size() - n, n, x) == 0;
  }
  int indexOf(const char *x) const { size_t p = s.find(x); return p == std::string::npos ? -1 : (int)p; }
  int indexOf(char c) const { size_t p = s.find(c); return p == std::string::npos ? -1 : (int)p; }
  int lastIndexOf(char c) const { size_t p = s.rfind(c); return p == std::string::npos ? -1 : (int)p; }
  void remove(unsigned int i) { if (i < s.size()) s.erase(i); }
  String substring(unsigned int a) const { return a < s.size() ? String(s.substr(a)) : String(); }
  String substring(unsigned int a, unsigned int b) const { return a < s.size() ? String(s.substr(a, b - a)) : String(); }
  long toInt() const { return atol(s.c_str()); }
  char operator[](unsigned int i) const { return i < s.size() ? s[i] : 0; }
  String &operator+=(const char *x) { s += x; return *this; }
  String &operator+=(const String &x) { s += x.s; return *this; }
};

static unsigned long g_millis = 0;
inline unsigned long millis() { return g_millis; }
inline void delay(unsigned long ms) { g_millis += ms; }

struct SerialShim {
  std::string out;                      // everything the board printed, for the tests to read
  void printf(const char *fmt, ...) {
    char buf[1024];
    va_list ap; va_start(ap, fmt); int n = vsnprintf(buf, sizeof(buf), fmt, ap); va_end(ap);
    if (n > 0) out.append(buf, std::min((size_t)n, sizeof(buf) - 1));
  }
  void println(const char *x = "") { out += x; out += "\n"; }
  void println(const String &x) { println(x.c_str()); }
  void print(const char *x) { out += x; }
  void print(const String &x) { print(x.c_str()); }
};
static SerialShim Serial;

// ---------------------------------------------------------------- files
struct FsState {
  std::map<std::string, std::string> files;
  std::set<std::string> dirs;
  size_t total = 0x160000;              // the default partition on an esp32dev
  size_t blockSize = 4096;
  int failWritesAfter = -1;             // >= 0: bytes still writable before "flash full"
  long cutAfterOps = -1;                // >= 0: changes still allowed before the power cut
  uint32_t tearSeed = 1;                // picks how much of a cut write lands
};
static FsState g_fs;

struct PowerCut {};

// True when this change is the one the power cut lands on.
inline bool shimCutNow() {
  if (g_fs.cutAfterOps < 0) return false;
  if (g_fs.cutAfterOps == 0) { g_fs.cutAfterOps = -1; return true; }
  g_fs.cutAfterOps--;
  return false;
}

static int  g_fsLockDepth = 0;
static bool g_fsCheckLock = false;
static int  g_fsLockViolations = 0;
inline void fsLock() {
  if (g_fsCheckLock && g_fsLockDepth > 0) g_fsLockViolations++;
  g_fsLockDepth++;
}
inline void fsUnlock() {
  if (g_fsCheckLock && g_fsLockDepth <= 0) g_fsLockViolations++;
  if (g_fsLockDepth > 0) g_fsLockDepth--;
}
inline void shimFsTouch() {
  if (g_fsCheckLock && g_fsLockDepth <= 0) g_fsLockViolations++;
}

class File {
 public:
  std::string path;
  std::string mode;
  size_t pos = 0;
  bool open = false, dir = false;
  std::vector<std::string> listing;
  size_t listIndex = 0;

  operator bool() const { return open; }
  std::string &data() { return g_fs.files[path]; }
  size_t size() { shimFsTouch(); return open && !dir ? data().size() : 0; }
  bool seek(size_t p) { shimFsTouch(); pos = p; return true; }
  size_t position() const { return pos; }
  int available() { shimFsTouch(); return open && !dir && pos < data().size() ? (int)(data().size() - pos) : 0; }
  int read(uint8_t *buf, size_t n) {
    shimFsTouch();
    if (!available()) return 0;
    size_t k = std::min(n, data().size() - pos);
    memcpy(buf, data().data() + pos, k);
    pos += k;
    return (int)k;
  }
  String readStringUntil(char term) {
    std::string out;
    while (available()) {
      char c = data()[pos++];
      if (c == term) break;
      out += c;
    }
    return String(out);
  }
  size_t write(const char *p, size_t n) {
    shimFsTouch();
    if (!open || mode == "r") return 0;
    if (shimCutNow()) {                                  // a torn write, then the lights go out
      g_fs.tearSeed = g_fs.tearSeed * 1103515245u + 12345u;
      size_t k = (size_t)((g_fs.tearSeed >> 8) % (n + 1));
      write(p, k);
      throw PowerCut();
    }
    if (g_fs.failWritesAfter >= 0) {
      size_t k = std::min(n, (size_t)g_fs.failWritesAfter);
      g_fs.failWritesAfter -= (int)k;
      n = k;
    }
    std::string &d = data();
    if (mode == "a") pos = d.size();
    if (pos > d.size()) d.resize(pos);
    d.replace(pos, std::min(n, d.size() - pos), p, n);
    pos += n;
    return n;
  }
  size_t write(const uint8_t *p, size_t n) { return write((const char *)p, n); }   // the Arduino signature
  size_t print(const String &x) { return write(x.s.data(), x.s.size()); }
  size_t print(const char *x) { return write(x, strlen(x)); }
  size_t print(char c) { return write(&c, 1); }
  size_t printf(const char *fmt, ...) {
    char buf[256];
    va_list ap; va_start(ap, fmt); int n = vsnprintf(buf, sizeof(buf), fmt, ap); va_end(ap);
    return write(buf, n > 0 ? (size_t)n : 0);
  }
  void close() { shimFsTouch(); open = false; }
  const char *name() const { size_t sl = path.rfind('/'); return path.c_str() + (sl == std::string::npos ? 0 : sl + 1); }
  bool isDirectory() const { return dir; }
  File openNextFile();
};

class LittleFSShim {
 public:
  bool begin(bool) { return true; }
  bool exists(const char *p) { shimFsTouch(); return g_fs.files.count(p) || g_fs.dirs.count(p); }
  bool exists(const String &p) { return exists(p.c_str()); }
  File open(const char *p, const char *mode = "r") {
    shimFsTouch();
    File f;
    std::string path(p);
    if (g_fs.dirs.count(path)) {
      f.path = path; f.open = true; f.dir = true; f.mode = "r";
      std::string pre = path + "/";
      for (auto &kv : g_fs.files) {
        if (kv.first.compare(0, pre.size(), pre) == 0 && kv.first.find('/', pre.size()) == std::string::npos)
          f.listing.push_back(kv.first);
      }
      return f;
    }
    std::string m(mode);
    if (m == "r" && !g_fs.files.count(path)) return f;
    if (m != "r" && shimCutNow()) throw PowerCut();
    if (m == "w") g_fs.files[path] = "";
    if (m == "a" && !g_fs.files.count(path)) g_fs.files[path] = "";
    f.path = path; f.mode = m; f.open = true; f.pos = 0;
    return f;
  }
  File open(const String &p, const char *mode = "r") { return open(p.c_str(), mode); }
  bool remove(const char *p) {
    shimFsTouch();
    if (shimCutNow()) throw PowerCut();
    return g_fs.files.erase(p) > 0;
  }
  bool remove(const String &p) { return remove(p.c_str()); }
  bool rename(const char *a, const char *b) {                // atomic, replaces b (as littlefs)
    shimFsTouch();
    if (shimCutNow()) throw PowerCut();
    if (!g_fs.files.count(a)) return false;
    g_fs.files[b] = g_fs.files[a];
    g_fs.files.erase(a);
    return true;
  }
  bool mkdir(const char *p) {
    shimFsTouch();
    if (shimCutNow()) throw PowerCut();
    g_fs.dirs.insert(p);
    return true;
  }
  size_t totalBytes() { shimFsTouch(); return g_fs.total; }
  size_t usedBytes() {
    shimFsTouch();
    size_t blocks = 2;                                  // superblock and root directory
    for (auto &kv : g_fs.files) blocks += (kv.second.size() + g_fs.blockSize - 1) / g_fs.blockSize + 0;
    return blocks * g_fs.blockSize;
  }
};
static LittleFSShim LittleFS;

inline File File::openNextFile() {
  shimFsTouch();
  File f;
  if (!dir || listIndex >= listing.size()) return f;
  f.path = listing[listIndex++];
  f.open = true; f.mode = "r";
  return f;
}

// ---------------------------------------------------------------- NVS
/*
 * Preferences, in memory. Values are keyed "namespace/key" in g_nvs, which
 * like the real NVS and g_fs outlives a "reboot": shimReboot() keeps them, and
 * the test makes its RAM objects (queue, SeqAllocator ...) afresh afterwards.
 * Only the calls the firmware uses are here; add more when a task needs them.
 *
 *   g_nvsFailWrites = true   every put* fails (returns 0), as a worn-out or
 *                            full NVS partition does
 *   g_nvsWrites              number of successful put and remove calls, so a test
 *                            can check how often the firmware writes flash
 *   g_fs.cutAfterOps         a power cut can land on a put or remove too (before it)
 */
static std::map<std::string, std::string> g_nvs;
static bool g_nvsFailWrites = false;
static int g_nvsFailAfter = -1;      // >= 0: that many more puts succeed, then ONE put fails (and it disarms)
static unsigned g_nvsWrites = 0;

class Preferences {
 public:
  bool begin(const char *ns, bool readOnly = false) {
    if (!ns || !*ns || strlen(ns) > 15) return false;       // NVS limit: 15 characters
    if (readOnly) {                                         // real NVS: a read-only open of a namespace
      std::string pre = std::string(ns) + "/";              // that holds no keys fails
      auto it = g_nvs.lower_bound(pre);
      if (it == g_nvs.end() || it->first.compare(0, pre.size(), pre) != 0) return false;
    }
    ns_ = ns; ro_ = readOnly; open_ = true;
    return true;
  }
  void end() { open_ = false; }
  bool isKey(const char *k) { return open_ && g_nvs.count(full(k)); }
  uint32_t getUInt(const char *k, uint32_t def = 0) {
    if (!isKey(k)) return def;
    return (uint32_t)strtoul(g_nvs[full(k)].c_str(), nullptr, 10);
  }
  size_t putUInt(const char *k, uint32_t v) { return put(k, std::to_string(v)) ? 4 : 0; }
  String getString(const char *k, const String &def = String()) {
    return isKey(k) ? String(g_nvs[full(k)]) : def;
  }
  size_t putString(const char *k, const String &v) { return put(k, v.s) ? v.s.size() : 0; }
  size_t putString(const char *k, const char *v) { return putString(k, String(v)); }
  bool remove(const char *k) {
    if (!open_ || ro_ || g_nvsFailWrites) return false;
    if (shimCutNow()) throw PowerCut();
    if (!g_nvs.erase(full(k))) return false;
    g_nvsWrites++;
    return true;
  }

 private:
  std::string ns_;
  bool ro_ = false, open_ = false;
  std::string full(const char *k) const { return ns_ + "/" + k; }
  bool put(const char *k, const std::string &v) {
    if (!open_ || ro_ || g_nvsFailWrites) return false;
    if (g_nvsFailAfter == 0) { g_nvsFailAfter = -1; return false; }
    if (g_nvsFailAfter > 0) g_nvsFailAfter--;
    if (shimCutNow()) throw PowerCut();
    g_nvs[full(k)] = v;
    g_nvsWrites++;
    return true;
  }
};

// A power cycle: the clock starts over; NVS and the filesystem keep what they hold.
inline void shimReboot() { g_millis = 0; }

// ---------------------------------------------------------------- esp_ota_* / esp_partition_* (additive; trial.h)
/*
 * Two app slots (0 = ota_0, 1 = ota_1) with the IDF's image states, enough to model the rollback
 * trial. g_ota holds the fake; shimOtaReset() puts it back. Failure knobs:
 *   markValidErr / rollbackErr   what the two calls return (ESP_OK by default)
 * Counters: markValidCalls, rollbackCalls. A successful rollback call sets `rebootRequested` and
 * marks the running slot INVALID, as the IDF does (it would not return).
 *
 * shimOtaBootloaderReboot() is the IDF bootloader with CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE on
 * a reset: an image still PENDING_VERIFY becomes ABORTED and the other slot runs (if it is
 * bootable); a NEW image becomes PENDING_VERIFY; a rollback request that happened before the
 * reset is honoured. It also does shimReboot() (millis restart, NVS kept).
 */
typedef int esp_err_t;
static const esp_err_t ESP_OK = 0;
static const esp_err_t ESP_FAIL = -1;
static const esp_err_t ESP_ERR_NOT_FOUND = 0x105;
static const esp_err_t ESP_ERR_OTA_ROLLBACK_FAILED = 0x1507;
static const esp_err_t ESP_ERR_OTA_ROLLBACK_INVALID_STATE = 0x1506;

typedef enum {
  ESP_OTA_IMG_NEW = 0x0U,
  ESP_OTA_IMG_PENDING_VERIFY = 0x1U,
  ESP_OTA_IMG_VALID = 0x2U,
  ESP_OTA_IMG_INVALID = 0x3U,
  ESP_OTA_IMG_ABORTED = 0x4U,
  ESP_OTA_IMG_UNDEFINED = 0xFFFFFFFFU,
} esp_ota_img_states_t;

struct esp_partition_t { int idx; uint32_t address; uint32_t size; char label[17]; };
struct esp_app_desc_t { char version[32]; };

struct ShimOta {
  esp_partition_t part[2] = {{0, 0x10000, 0x140000, "app0"}, {1, 0x150000, 0x140000, "app1"}};
  esp_ota_img_states_t state[2] = {ESP_OTA_IMG_VALID, ESP_OTA_IMG_UNDEFINED};
  std::string bytes[2];                         // first bytes of each slot's image
  std::string version[2] = {"1.7.0", ""};       // esp_app_desc_t.version of each slot
  bool bootable[2] = {true, false};
  int running = 0;
  esp_err_t markValidErr = ESP_OK, rollbackErr = ESP_OK, stateErr = ESP_OK;
  int markValidCalls = 0, rollbackCalls = 0;
  bool rebootRequested = false;
};
static ShimOta g_ota;
inline void shimOtaReset() { g_ota = ShimOta(); }

inline const esp_partition_t *esp_ota_get_running_partition() { return &g_ota.part[g_ota.running]; }
inline esp_err_t esp_ota_get_state_partition(const esp_partition_t *p, esp_ota_img_states_t *s) {
  if (!p || !s) return ESP_FAIL;
  if (g_ota.stateErr != ESP_OK) return g_ota.stateErr;
  if (g_ota.state[p->idx] == ESP_OTA_IMG_UNDEFINED) return ESP_ERR_NOT_FOUND;
  *s = g_ota.state[p->idx];
  return ESP_OK;
}
inline esp_err_t esp_ota_mark_app_valid_cancel_rollback() {
  g_ota.markValidCalls++;
  if (g_ota.markValidErr != ESP_OK) return g_ota.markValidErr;
  if (g_ota.state[g_ota.running] != ESP_OTA_IMG_PENDING_VERIFY) return ESP_OK;
  g_ota.state[g_ota.running] = ESP_OTA_IMG_VALID;
  return ESP_OK;
}
// Is the slot other than the running one something a rollback may return to? (My reading of IDF
// esp_ota_mark_app_invalid_rollback_and_reboot: it looks up the previous app slot and returns
// ESP_ERR_OTA_ROLLBACK_FAILED when there is none that is bootable and whose otadata state is not
// UNDEFINED / INVALID / ABORTED. Task 19 bench-verifies.)
inline bool shimOtaRollbackTarget() {
  int o = 1 - g_ota.running;
  if (!g_ota.bootable[o]) return false;
  esp_ota_img_states_t s = g_ota.state[o];
  return !(s == ESP_OTA_IMG_UNDEFINED || s == ESP_OTA_IMG_INVALID || s == ESP_OTA_IMG_ABORTED);
}
inline esp_err_t esp_ota_mark_app_invalid_rollback_and_reboot() {
  g_ota.rollbackCalls++;
  if (g_ota.rollbackErr != ESP_OK) return g_ota.rollbackErr;
  if (!shimOtaRollbackTarget()) return ESP_ERR_OTA_ROLLBACK_FAILED;
  g_ota.state[g_ota.running] = ESP_OTA_IMG_INVALID;
  g_ota.rebootRequested = true;
  return ESP_OK;
}
inline const esp_partition_t *esp_ota_get_last_invalid_partition() {
  for (int i = 0; i < 2; i++)
    if (i != g_ota.running && (g_ota.state[i] == ESP_OTA_IMG_INVALID || g_ota.state[i] == ESP_OTA_IMG_ABORTED))
      return &g_ota.part[i];
  return nullptr;
}
inline esp_err_t esp_ota_get_partition_description(const esp_partition_t *p, esp_app_desc_t *d) {
  if (!p || !d || g_ota.version[p->idx].empty()) return ESP_ERR_NOT_FOUND;
  memset(d, 0, sizeof *d);
  strncpy(d->version, g_ota.version[p->idx].c_str(), sizeof d->version - 1);
  return ESP_OK;
}
inline esp_err_t esp_partition_read(const esp_partition_t *p, size_t off, void *dst, size_t n) {
  if (!p || off + n > g_ota.bytes[p->idx].size()) return ESP_FAIL;
  memcpy(dst, g_ota.bytes[p->idx].data() + off, n);
  return ESP_OK;
}
// Install an image into the idle slot, as Update does: state NEW, selected for next boot.
inline void shimOtaInstall(const std::string &ver, const std::string &bytes) {
  int o = 1 - g_ota.running;
  g_ota.version[o] = ver; g_ota.bytes[o] = bytes;
  g_ota.state[o] = ESP_OTA_IMG_NEW; g_ota.bootable[o] = true;
}
// A box flashed over the serial cable: the image sits in ota_0, there is no otadata, so its state
// is UNDEFINED (esp_ota_get_state_partition fails: trialBegin does nothing) and ota_1 holds nothing.
// My reading of IDF: with no otadata the bootloader boots the first OTA slot (ota_0); the runtime
// rollback call finds no previous slot with a usable state and returns ESP_ERR_OTA_ROLLBACK_FAILED,
// while a RESET of a pending ota_1 image still falls back to ota_0 because the bootloader only needs
// a bootable image there. So after the first OTA a refused runtime rollback does NOT mean a reset
// would strand the box. Task 19 bench-verifies this.
inline void shimOtaSerialFlashed(const std::string &ver = "1.7.0") {
  shimOtaReset();
  g_ota.state[0] = ESP_OTA_IMG_UNDEFINED; g_ota.state[1] = ESP_OTA_IMG_UNDEFINED;
  g_ota.version[0] = ver; g_ota.bootable[0] = true; g_ota.bootable[1] = false; g_ota.running = 0;
}
// A reset (any cause) as the rollback-enabled bootloader sees it. Never runs a non-bootable slot.
inline void shimOtaBootloaderReboot() {
  shimReboot();
  g_ota.rebootRequested = false;
  int r = g_ota.running, o = 1 - r;
  if (g_ota.state[r] == ESP_OTA_IMG_INVALID) { if (g_ota.bootable[o]) g_ota.running = o; return; }   // explicit rollback
  if (g_ota.state[r] == ESP_OTA_IMG_PENDING_VERIFY) {                         // never validated: aborted
    g_ota.state[r] = ESP_OTA_IMG_ABORTED;
    if (g_ota.bootable[o]) g_ota.running = o;
    return;
  }
  if (g_ota.state[o] == ESP_OTA_IMG_NEW && g_ota.bootable[o]) {               // an installed update boots
    g_ota.running = o;
    g_ota.state[o] = ESP_OTA_IMG_PENDING_VERIFY;
  }
}
