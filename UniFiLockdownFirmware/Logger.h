// Logger.h - serial + persistent ring-buffer logging.
//
// Every line goes to the serial port immediately and into a fixed-size ring
// buffer in flash. Once the ring is full the oldest bytes are overwritten, so
// the on-flash log never grows past LOG_CAPACITY_BYTES.

#pragma once

#include <Arduino.h>

enum LogLevel { LOG_LEVEL_DEBUG, LOG_LEVEL_INFO, LOG_LEVEL_WARN, LOG_LEVEL_ERROR };

// Mounts the ring buffer file, pre-allocating it on first boot. Safe to call
// before the filesystem is available; logging then degrades to serial only.
void logBegin();

void logPrintf(LogLevel level, const char *tag, const char *fmt, ...);

// Writes the whole ring to `out`, oldest line first.
void logDumpTo(Print &out);

void logClear();

// Bytes currently held in the ring (never exceeds LOG_CAPACITY_BYTES).
size_t logUsedBytes();

// Pushes staged bytes to flash. Called automatically by logTick().
void logFlush();

// Call from loop(); flushes on an interval so a crash loses at most a few
// seconds of log.
void logTick();

// Monotonically increasing across power cycles; lets you tell reboots apart in
// a dumped log.
uint32_t logBootId();

#define LOGD(tag, ...) logPrintf(LOG_LEVEL_DEBUG, tag, __VA_ARGS__)
#define LOGI(tag, ...) logPrintf(LOG_LEVEL_INFO, tag, __VA_ARGS__)
#define LOGW(tag, ...) logPrintf(LOG_LEVEL_WARN, tag, __VA_ARGS__)
#define LOGE(tag, ...) logPrintf(LOG_LEVEL_ERROR, tag, __VA_ARGS__)
