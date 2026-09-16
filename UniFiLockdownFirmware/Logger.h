// Logger.h - serial + persistent rotating-file logging.
//
// Every line goes to the serial port immediately and into a set of rotating
// files in flash. Lines are appended to the newest file; once it reaches
// LOG_FILE_BYTES a new one starts and the oldest is deleted, so the on-flash
// log rolls off at roughly LOG_CAPACITY_BYTES.

#pragma once

#include <Arduino.h>

enum LogLevel { LOG_LEVEL_DEBUG, LOG_LEVEL_INFO, LOG_LEVEL_WARN, LOG_LEVEL_ERROR };

// Opens the log directory and resumes appending to the newest file. Safe to
// call before the filesystem is available; logging then degrades to serial only.
void logBegin();

void logPrintf(LogLevel level, const char *tag, const char *fmt, ...);

// Writes every retained file to `out`, oldest line first.
void logDumpTo(Print &out);

void logClear();

// Bytes currently held on flash across all retained files. Rolls off in whole
// files, so this sits somewhere below LOG_CAPACITY_BYTES.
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
