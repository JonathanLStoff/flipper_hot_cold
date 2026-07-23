#pragma once

#include <furi.h>
#include <storage/storage.h>

// Crash-resilient debug log written to the SD card, separate from the
// system-wide FURI_LOG stream (which needs a serial terminal to capture).
// Every call opens the file in append mode, writes one line, and closes
// it again immediately - slower than keeping a handle open, but it means
// a hard fault a moment later doesn't lose whatever was already logged,
// which matters a lot when the whole point is diagnosing a crash.
//
// Pull /ext/apps_data/hot_cold/hot_cold.log off the SD card after
// reproducing an issue.
#define APPLOG_PATH APP_DATA_PATH("hot_cold.log")

// Truncates the log file for a fresh run. Safe to call once at app start;
// does nothing (silently) if it can't open the file.
void applog_init(Storage* storage);

// Just clears the internal Storage pointer - doesn't touch the file.
void applog_free(void);

// printf-style. No-op if applog_init() wasn't called or failed.
void applog(const char* fmt, ...);
