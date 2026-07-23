#include "mac_vendor.h"
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

// Deployed alongside the debug log - see applog.h's APPLOG_PATH for the
// same pattern.
#define MAC_VENDOR_CSV_PATH APP_DATA_PATH("oui_vendors.csv")

// Longest real line observed in the CSV is ~116 bytes (vendor names run
// long); this is comfortably above that with room to spare.
#define LINE_BUF_SIZE 160
#define MAX_SEARCH_ITERATIONS 40

struct MacVendorDb {
    Storage* storage;
    File* file;
    uint64_t file_size;
};

MacVendorDb* mac_vendor_db_alloc(Storage* storage) {
    MacVendorDb* db = malloc(sizeof(MacVendorDb));
    db->storage = storage;
    db->file = storage_file_alloc(storage);
    if(storage_file_open(db->file, MAC_VENDOR_CSV_PATH, FSAM_READ, FSOM_OPEN_EXISTING)) {
        db->file_size = storage_file_size(db->file);
    } else {
        storage_file_close(db->file);
        db->file_size = 0;
    }
    return db;
}

void mac_vendor_db_free(MacVendorDb* db) {
    storage_file_close(db->file);
    storage_file_free(db->file);
    free(db);
}

// Finds the start of the next complete line at-or-after `offset` (skips
// past whatever partial line `offset` lands in the middle of - standard
// technique for binary-searching a sorted text file by byte offset
// instead of by line number, which we don't know without reading the
// whole thing). Returns false if there's no complete line left before EOF.
static bool find_line_start(File* file, uint64_t offset, uint64_t file_size, uint64_t* out_start) {
    if(offset == 0) {
        *out_start = 0;
        return file_size > 0;
    }
    if(offset >= file_size) return false;

    storage_file_seek(file, (uint32_t)offset, true);
    uint8_t buf[64];
    uint64_t pos = offset;
    while(pos < file_size) {
        size_t to_read = sizeof(buf);
        if(pos + to_read > file_size) to_read = (size_t)(file_size - pos);
        size_t got = storage_file_read(file, buf, to_read);
        if(got == 0) break;
        for(size_t i = 0; i < got; i++) {
            if(buf[i] == '\n') {
                *out_start = pos + i + 1;
                return *out_start < file_size;
            }
        }
        pos += got;
    }
    return false;
}

// Reads the line starting exactly at `line_start` into `line_buf`
// (stripping the trailing \n/\r). One chunked read rather than
// byte-at-a-time - lines are short, so a single storage_file_read easily
// covers one.
static bool read_line(File* file, uint64_t line_start, char* line_buf, size_t line_buf_size) {
    storage_file_seek(file, (uint32_t)line_start, true);
    size_t got = storage_file_read(file, (uint8_t*)line_buf, line_buf_size - 1);
    size_t len = 0;
    while(len < got && line_buf[len] != '\n' && line_buf[len] != '\r') len++;
    line_buf[len] = '\0';
    return len > 0;
}

// Splits "OUI,Vendor Name" - only the *first* comma matters, since vendor
// names themselves routinely contain commas ("Cisco Systems, Inc").
static bool parse_line(
    const char* line,
    char* oui_out,
    size_t oui_out_size,
    char* vendor_out,
    size_t vendor_out_size) {
    const char* comma = strchr(line, ',');
    if(!comma) return false;

    size_t oui_len = (size_t)(comma - line);
    if(oui_len == 0 || oui_len >= oui_out_size) return false;
    memcpy(oui_out, line, oui_len);
    oui_out[oui_len] = '\0';

    strlcpy(vendor_out, comma + 1, vendor_out_size);
    return true;
}

bool mac_vendor_lookup(MacVendorDb* db, const char* mac, char* vendor_out, size_t vendor_out_size) {
    if(db->file_size == 0) return false;

    // "AA:BB:CC:DD:EE:FF" -> "AABBCCDDEEFF", uppercase, for comparing
    // against the CSV's OUI column (which is written the same way, no
    // separators).
    char key[13];
    size_t k = 0;
    for(const char* p = mac; *p != '\0' && k < 12; p++) {
        if(*p == ':') continue;
        key[k++] = (char)toupper((unsigned char)*p);
    }
    key[k] = '\0';
    if(k < 6) return false;

    uint64_t lo = 0, hi = db->file_size;
    char line_buf[LINE_BUF_SIZE];
    char best_vendor[64] = {0};
    size_t best_len = 0;
    bool found = false;

    for(int iter = 0; iter < MAX_SEARCH_ITERATIONS && lo < hi; iter++) {
        uint64_t mid = lo + (hi - lo) / 2;
        uint64_t line_start;
        if(!find_line_start(db->file, mid, db->file_size, &line_start) || line_start >= hi) {
            hi = mid;
            continue;
        }

        if(!read_line(db->file, line_start, line_buf, sizeof(line_buf))) {
            hi = mid;
            continue;
        }

        char oui[16];
        char vendor[64];
        if(!parse_line(line_buf, oui, sizeof(oui), vendor, sizeof(vendor))) {
            lo = line_start + strlen(line_buf) + 1;
            continue;
        }

        size_t oui_len = strlen(oui);
        int cmp = strncmp(key, oui, oui_len);
        if(cmp == 0) {
            // A match - but the CSV mixes 24/28/36-bit prefixes, so a
            // *more specific* (longer) match might sort immediately
            // after this one. Keep the best one seen and keep searching
            // the right half rather than stopping here.
            if(oui_len > best_len) {
                best_len = oui_len;
                strlcpy(best_vendor, vendor, sizeof(best_vendor));
                found = true;
            }
            lo = line_start + strlen(line_buf) + 1;
        } else if(cmp < 0) {
            hi = line_start;
        } else {
            lo = line_start + strlen(line_buf) + 1;
        }
    }

    if(found) strlcpy(vendor_out, best_vendor, vendor_out_size);
    return found;
}
