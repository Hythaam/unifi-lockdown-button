#include "Logger.h"

#include <LittleFS.h>
#include <Preferences.h>
#include <stdarg.h>
#include <time.h>

#include "hw_config.h"

namespace {

// File layout: [16 byte header][LOG_CAPACITY_BYTES of ring data]
constexpr uint32_t kMagic = 0x31474C52;  // "RLG1"
constexpr uint32_t kVersion = 1;
constexpr size_t kHeaderSize = 16;
constexpr size_t kCapacity = LOG_CAPACITY_BYTES;

// Staged in RAM so we are not doing a flash write per log line.
constexpr size_t kStageSize = 4096;
constexpr size_t kFlushThreshold = 2048;
constexpr uint32_t kFlushIntervalMs = 5000;

File g_file;
bool g_ready = false;
uint32_t g_head = 0;     // write offset within the data region
uint32_t g_wrapped = 0;  // 1 once the ring has overwritten at least once
uint8_t g_stage[kStageSize];
size_t g_stageLen = 0;
uint32_t g_lastFlushMs = 0;
uint32_t g_bootId = 0;

const char *levelName(LogLevel level) {
  switch (level) {
    case LOG_LEVEL_DEBUG: return "DEBUG";
    case LOG_LEVEL_INFO: return "INFO ";
    case LOG_LEVEL_WARN: return "WARN ";
    default: return "ERROR";
  }
}

void writeHeader() {
  if (!g_ready) return;
  uint32_t hdr[4] = {kMagic, kVersion, g_head, g_wrapped};
  g_file.seek(0);
  g_file.write(reinterpret_cast<const uint8_t *>(hdr), sizeof(hdr));
  g_file.flush();
}

bool preallocate() {
  File f = LittleFS.open(LOG_FILE_PATH, "w", true);
  if (!f) return false;
  uint32_t hdr[4] = {kMagic, kVersion, 0, 0};
  f.write(reinterpret_cast<const uint8_t *>(hdr), sizeof(hdr));
  uint8_t zeros[256];
  memset(zeros, 0, sizeof(zeros));
  size_t remaining = kCapacity;
  while (remaining) {
    size_t n = remaining < sizeof(zeros) ? remaining : sizeof(zeros);
    if (f.write(zeros, n) != n) {
      f.close();
      return false;
    }
    remaining -= n;
  }
  f.close();
  return true;
}

// Appends into the ring, splitting across the wrap point if needed.
void ringWrite(const uint8_t *data, size_t len) {
  if (!g_ready || len == 0) return;
  if (len > kCapacity) {  // absurdly long single write; keep only the tail
    data += len - kCapacity;
    len = kCapacity;
  }
  size_t firstChunk = kCapacity - g_head;
  if (firstChunk > len) firstChunk = len;
  g_file.seek(kHeaderSize + g_head);
  g_file.write(data, firstChunk);
  g_head += firstChunk;
  if (g_head >= kCapacity) {
    g_head = 0;
    g_wrapped = 1;
  }
  size_t rest = len - firstChunk;
  if (rest) {
    g_file.seek(kHeaderSize);
    g_file.write(data + firstChunk, rest);
    g_head = rest;
    g_wrapped = 1;
  }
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

}  // namespace

void logBegin() {
  Preferences prefs;
  if (prefs.begin("bootinfo", false)) {
    g_bootId = prefs.getUInt("boots", 0) + 1;
    prefs.putUInt("boots", g_bootId);
    prefs.end();
  }

  g_file = LittleFS.open(LOG_FILE_PATH, "r+");
  bool needsInit = !g_file || g_file.size() < kHeaderSize + kCapacity;
  if (!needsInit) {
    uint32_t hdr[4] = {0, 0, 0, 0};
    g_file.seek(0);
    g_file.read(reinterpret_cast<uint8_t *>(hdr), sizeof(hdr));
    if (hdr[0] != kMagic || hdr[1] != kVersion || hdr[2] >= kCapacity) {
      needsInit = true;
    } else {
      g_head = hdr[2];
      g_wrapped = hdr[3] ? 1 : 0;
    }
  }

  if (needsInit) {
    if (g_file) g_file.close();
    Serial.println(F("[log] initialising 1 MiB log ring, this takes a moment..."));
    if (!preallocate()) {
      Serial.println(F("[log] ERROR: could not create log ring; serial-only logging"));
      return;
    }
    g_file = LittleFS.open(LOG_FILE_PATH, "r+");
    g_head = 0;
    g_wrapped = 0;
  }

  if (!g_file) {
    Serial.println(F("[log] ERROR: log ring unavailable; serial-only logging"));
    return;
  }
  g_ready = true;
  g_lastFlushMs = millis();
}

void logPrintf(LogLevel level, const char *tag, const char *fmt, ...) {
  char prefix[72];
  stampPrefix(prefix, sizeof(prefix), level, tag);

  char body[320];
  va_list args;
  va_start(args, fmt);
  vsnprintf(body, sizeof(body), fmt, args);
  va_end(args);

  Serial.print(prefix);
  Serial.println(body);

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
  if (!g_ready || g_stageLen == 0) return;
  ringWrite(g_stage, g_stageLen);
  g_stageLen = 0;
  writeHeader();
  g_lastFlushMs = millis();
}

void logTick() {
  if (g_stageLen && millis() - g_lastFlushMs >= kFlushIntervalMs) logFlush();
}

size_t logUsedBytes() {
  if (!g_ready) return 0;
  return g_wrapped ? kCapacity : g_head;
}

uint32_t logBootId() { return g_bootId; }

void logDumpTo(Print &out) {
  logFlush();
  if (!g_ready) {
    out.println(F("(persistent log unavailable - filesystem not mounted)"));
    return;
  }

  uint8_t buf[512];
  // After a wrap the oldest bytes start mid-line; drop that fragment.
  bool skippingFragment = g_wrapped != 0;

  auto emit = [&](uint32_t start, uint32_t len) {
    uint32_t off = start;
    uint32_t remaining = len;
    while (remaining) {
      size_t want = remaining < sizeof(buf) ? remaining : sizeof(buf);
      g_file.seek(kHeaderSize + off);
      size_t got = g_file.read(buf, want);
      if (got == 0) return;
      size_t begin = 0;
      if (skippingFragment) {
        bool found = false;
        for (size_t i = 0; i < got; i++) {
          if (buf[i] == '\n') {
            begin = i + 1;
            found = true;
            break;
          }
        }
        if (!found) {
          off += got;
          remaining -= got;
          continue;
        }
        skippingFragment = false;
      }
      if (got > begin) out.write(buf + begin, got - begin);
      off += got;
      remaining -= got;
    }
  };

  if (g_wrapped) {
    emit(g_head, kCapacity - g_head);
    emit(0, g_head);
  } else {
    emit(0, g_head);
  }
  out.flush();
}

void logClear() {
  if (!g_ready) return;
  g_stageLen = 0;
  g_head = 0;
  g_wrapped = 0;
  writeHeader();
}
