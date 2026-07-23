#include "applog.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

static Storage* applog_storage = NULL;

void applog_init(Storage* storage) {
    applog_storage = storage;

    File* file = storage_file_alloc(storage);
    if(storage_file_open(file, APPLOG_PATH, FSAM_WRITE, FSOM_CREATE_ALWAYS)) {
        static const char header[] = "=== Hot Cold Tracker log ===\n";
        storage_file_write(file, header, strlen(header));
    }
    storage_file_close(file);
    storage_file_free(file);
}

void applog_free(void) {
    applog_storage = NULL;
}

void applog(const char* fmt, ...) {
    if(!applog_storage) return;

    char line[192];
    int prefix_len = snprintf(line, sizeof(line), "[%8lu] ", (unsigned long)furi_get_tick());
    if(prefix_len < 0) prefix_len = 0;
    if((size_t)prefix_len >= sizeof(line)) prefix_len = (int)sizeof(line) - 1;

    va_list args;
    va_start(args, fmt);
    int written = vsnprintf(line + prefix_len, sizeof(line) - (size_t)prefix_len - 1, fmt, args);
    va_end(args);
    if(written < 0) written = 0;

    size_t total = (size_t)prefix_len + (size_t)written;
    if(total > sizeof(line) - 2) total = sizeof(line) - 2;
    line[total++] = '\n';

    File* file = storage_file_alloc(applog_storage);
    if(storage_file_open(file, APPLOG_PATH, FSAM_WRITE, FSOM_OPEN_APPEND)) {
        storage_file_write(file, line, total);
    }
    storage_file_close(file);
    storage_file_free(file);
}
