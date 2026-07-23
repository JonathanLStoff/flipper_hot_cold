#pragma once

#include <furi.h>
#include <storage/storage.h>

// Looks up a MAC address's vendor name from vendor_db/oui_vendors.csv
// (deployed to APP_DATA_PATH("oui_vendors.csv") on the SD card - see
// scripts/install_to_sd.py). The CSV is ~1.6MB/54k lines, sorted
// ascending by OUI prefix as plain text - way too big to load into RAM
// on an embedded device, so this does a binary search directly over file
// byte offsets (via Storage's seek/read), the same technique a database
// index uses, needing ~O(log n) (~16) seeks/reads instead of a full
// linear scan.
typedef struct MacVendorDb MacVendorDb;

// Opens the CSV (if present - `db` still works, just never finds
// anything, if the file is missing so callers don't need a NULL check
// everywhere).
MacVendorDb* mac_vendor_db_alloc(Storage* storage);
void mac_vendor_db_free(MacVendorDb* db);

// `mac` is "AA:BB:CC:DD:EE:FF" format. On a match, writes the vendor name
// (truncated to fit) into `vendor_out` and returns true. The CSV mixes
// standard 24-bit OUIs with longer 28-/36-bit sub-delegated prefixes
// (e.g. both "0055DA" and "0055DA1" can appear as separate rows for
// different assignees within the same OUI) - this returns whichever
// matching prefix is the *longest* (most specific).
bool mac_vendor_lookup(MacVendorDb* db, const char* mac, char* vendor_out, size_t vendor_out_size);
