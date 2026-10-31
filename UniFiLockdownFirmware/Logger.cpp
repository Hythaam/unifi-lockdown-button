#include "Logger.h"

#include <LittleFS.h>
#include <Preferences.h>
#include <algorithm>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <stdarg.h>
#include <time.h>

#include "hw_config.h"

namespace {

// Log files are LOG_DIR/<8-digit index>.log, indices increasing forever. The
// newest is held open for appending; the oldest is deleted once there are more
// than LOG_MAX_FILES of them. The index range is recovered by scanning the
// directory at boot, so there is no head pointer or header to corrupt.
constexpr size_t kFileBytes = LOG_FILE_BYTES;
constexpr uint32_t kMaxFiles = LOG_MAX_FILES;

// Staged in RAM so we are not doing a flash write per log line.
constexpr size_t kStageSize = 4096;
constexpr size_t kFlushThreshold = 2048;
constexpr uint32_t kFlushIntervalMs = 5000;

File g_tail;
bool g_ready = false;
uint32_t g_oldest = 0;  // lowest index present
uint32_t g_newest = 0;  // highest index present; this is the open tail
uint32_t g_tailBytes = 0;
uint8_t g_stage[kStageSize];
size_t g_stageLen = 0;
uint32_t g_lastFlushMs = 0;
uint32_t g_bootId = 0;

// Lockdown door calls run on worker tasks that log, so every entry point that
// touches the stage buffer or the tail file holds this. Recursive because
// logPrintf can call logFlush. Created on first use, which is in setup()
// before any worker exists.
SemaphoreHandle_t g_lock = nullptr;

class LogLock {
 public:
  LogLock() {
    if (!g_lock) g_lock = xSemaphoreCreateRecursiveMutex();
    if (g_lock) xSemaphoreTakeRecursive(g_lock, portMAX_DELAY);
  }
  ~LogLock() {
    if (g_lock) xSemaphoreGiveRecursive(g_lock);
  }
};

const char *levelName(LogLevel level) {
  switch (level) {
    case LOG_LEVEL_DEBUG: return "DEBUG";
    case LOG_LEVEL_INFO: return "INFO ";
    case LOG_LEVEL_WARN: return "WARN ";
    default: return "ERROR";
  }
}

void filePath(uint32_t index, char *out, size_t outLen) {
  snprintf(out, outLen, LOG_DIR "/%08lu.log", static_cast<unsigned long>(index));
}

// Accepts "<digits>.log", with or without a leading directory, which is what
// File::name() returns depending on core version.
bool parseIndex(const char *name, uint32_t *indexOut) {
  const char *base = strrchr(name, '/');
  base = base ? base + 1 : name;

  const char *dot = strchr(base, '.');
  if (!dot || strcmp(dot, ".log") != 0 || dot == base) return false;
  for (const char *c = base; c < dot; c++) {
    if (*c < '0' || *c > '9') return false;
  }
  *indexOut = static_cast<uint32_t>(strtoul(base, nullptr, 10));
  return true;
}

// Finds the existing index range. Returns false when the directory holds no
// log files yet.
bool scanRange(uint32_t *oldestOut, uint32_t *newestOut) {
  File dir = LittleFS.open(LOG_DIR);
  if (!dir || !dir.isDirectory()) {
    if (dir) dir.close();
    return false;
  }

  bool found = false;
  uint32_t lo = 0, hi = 0;
  while (File entry = dir.openNextFile()) {
    uint32_t index;
    if (!entry.isDirectory() && parseIndex(entry.name(), &index)) {
      if (!found || index < lo) lo = index;
      if (!found || index > hi) hi = index;
      found = true;
    }
    entry.close();
  }
  dir.close();

  if (found) {
    *oldestOut = lo;
    *newestOut = hi;
  }
  return found;
}

void pruneOldest() {
  while (g_newest - g_oldest + 1 > kMaxFiles) {
    char path[48];
    filePath(g_oldest, path, sizeof(path));
    LittleFS.remove(path);
    g_oldest++;
  }
}

// Starts a new tail file. Caller closes the previous one.
bool openTail(uint32_t index, const char *mode) {
  char path[48];
  filePath(index, path, sizeof(path));
  g_tail = LittleFS.open(path, mode, true);
  if (!g_tail) return false;
  g_tailBytes = static_cast<uint32_t>(g_tail.size());
  return true;
}

// Rolls over when `incoming` would push the tail past kFileBytes, so a flush is
// never split across two files.
bool ensureRoom(size_t incoming) {
  if (g_tailBytes + incoming <= kFileBytes) return true;

  g_tail.close();
  g_newest++;
  if (!openTail(g_newest, "w")) {
    g_ready = false;
    return false;
  }
  pruneOldest();
  return true;
}

void stampPrefix(char *out, size_t outLen, LogLevel level, const char *tag) {
  time_t now = time(nullptr);
  if (now > 1700000000) {  // wall clock has been set by SNTP
    struct tm tmv;
    gmtime_r(&now, &tmv);
    char iso[24];
    strftime(iso, sizeof(iso), "%Y-%m-%dT%H:%M:%SZ", &tmv);
    snprintf(out, outLen, "%s [%s] [b%lu] %-8s ", iso, levelName(level),
             static_cast<unsigned long>(g_bootId), tag);
  } else {
    snprintf(out, outLen, "boot%lu+%8lums [%s] %-8s ",
             static_cast<unsigned long>(g_bootId),
             static_cast<unsigned long>(millis()), levelName(level), tag);
  }
}

// While USB is plugged into a computer that is not reading the port, every
// Serial write blocks for ~2 s before giving up (HWCDC: 20 x 100 ms). A line
// is three writes, made while holding the log lock, so each log line stalled
// the lockdown by ~6 s and serialized the door workers (2026-10-31 release
// took 2 min 47 s). The echo therefore goes out only if the whole line fits
// in the transmit buffer now; the flash log keeps every line regardless.
void echoToSerial(const char *prefix, const char *body) {
  char line[400];
  int len = snprintf(line, sizeof(line), "%s%s\r\n", prefix, body);
  if (len <= 0) return;
  size_t n = std::min(static_cast<size_t>(len), sizeof(line) - 1);
  if (static_cast<size_t>(Serial.availableForWrite()) >= n) {
    Serial.write(reinterpret_cast<const uint8_t *>(line), n);
  }
}

}  // namespace

void logBegin() {
  Preferences prefs;
  if (prefs.begin("bootinfo", false)) {
    g_bootId = prefs.getUInt("boots", 0) + 1;
    prefs.putUInt("boots", g_bootId);
    prefs.end();
  }

  if (!LittleFS.exists(LOG_DIR) && !LittleFS.mkdir(LOG_DIR)) {
    Serial.println(F("[log] ERROR: could not create " LOG_DIR "; serial-only logging"));
    return;
  }

  bool opened;
  if (scanRange(&g_oldest, &g_newest)) {
    // Resume appending to the newest file, rolling over if it is already full.
    opened = openTail(g_newest, "a");
    if (opened && g_tailBytes >= kFileBytes) {
      g_tail.close();
      g_newest++;
      opened = openTail(g_newest, "w");
    }
  } else {
    g_oldest = g_newest = 1;
    opened = openTail(g_newest, "w");
  }

  if (!opened) {
    Serial.println(F("[log] ERROR: log file unavailable; serial-only logging"));
    return;
  }

  g_ready = true;
  pruneOldest();
  g_lastFlushMs = millis();
}

void logPrintf(LogLevel level, const char *tag, const char *fmt, ...) {
  LogLock lock;
  char prefix[72];
  stampPrefix(prefix, sizeof(prefix), level, tag);

  char body[320];
  va_list args;
  va_start(args, fmt);
  vsnprintf(body, sizeof(body), fmt, args);
  va_end(args);

  echoToSerial(prefix, body);

  if (!g_ready) return;

  size_t prefixLen = strlen(prefix);
  size_t bodyLen = strlen(body);
  if (g_stageLen + prefixLen + bodyLen + 1 > kStageSize) logFlush();
  if (prefixLen + bodyLen + 1 > kStageSize) return;  // cannot happen with the sizes above

  memcpy(g_stage + g_stageLen, prefix, prefixLen);
  g_stageLen += prefixLen;
  memcpy(g_stage + g_stageLen, body, bodyLen);
  g_stageLen += bodyLen;
  g_stage[g_stageLen++] = '\n';

  if (g_stageLen >= kFlushThreshold) logFlush();
}

void logFlush() {
  LogLock lock;
  if (!g_ready || g_stageLen == 0) return;

  if (ensureRoom(g_stageLen)) {
    g_tailBytes += g_tail.write(g_stage, g_stageLen);
    g_tail.flush();
  }

  // Dropped either way: staging more would cost log lines we can still print to
  // the serial port, and the buffer must not grow without bound.
  g_stageLen = 0;
  g_lastFlushMs = millis();
}

void logTick() {
  if (g_stageLen && millis() - g_lastFlushMs >= kFlushIntervalMs) logFlush();
}

size_t logUsedBytes() {
  LogLock lock;
  if (!g_ready) return 0;
  size_t total = g_tailBytes;
  for (uint32_t i = g_oldest; i < g_newest; i++) {
    char path[48];
    filePath(i, path, sizeof(path));
    File f = LittleFS.open(path, "r");
    if (!f) continue;
    total += f.size();
    f.close();
  }
  return total;
}

uint32_t logBootId() { return g_bootId; }

void logDumpTo(Print &out) {
  LogLock lock;
  logFlush();
  if (!g_ready) {
    out.println(F("(persistent log unavailable - filesystem not mounted)"));
    return;
  }

  uint8_t buf[512];
  for (uint32_t i = g_oldest; i <= g_newest; i++) {
    char path[48];
    filePath(i, path, sizeof(path));
    File f = LittleFS.open(path, "r");
    if (!f) continue;
    size_t got;
    while ((got = f.read(buf, sizeof(buf))) > 0) {
      // A short write means the reader went away (see echoToSerial). Stop
      // rather than block ~2 s per chunk with the log lock held.
      if (out.write(buf, got) != got) {
        f.close();
        return;
      }
    }
    f.close();
  }
  out.flush();
}

void logClear() {
  LogLock lock;
  if (!g_ready) return;
  g_stageLen = 0;
  g_tail.close();

  for (uint32_t i = g_oldest; i <= g_newest; i++) {
    char path[48];
    filePath(i, path, sizeof(path));
    LittleFS.remove(path);
  }

  // Keep counting up rather than reusing names, so a half-deleted state cannot
  // leave a stale file that outlives the ones we just wrote.
  g_oldest = g_newest = g_newest + 1;
  if (!openTail(g_newest, "w")) {
    g_ready = false;
    Serial.println(F("[log] ERROR: could not reopen log after clear; serial-only logging"));
  }
}
