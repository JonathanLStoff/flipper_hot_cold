#pragma once

#include <furi.h>
#include <stdint.h>

// Same idea as helpers/rfid_scan.h but for the 13.56MHz NFC front end:
// no continuous RSSI, so we bump a 0-100 "freshness" score whenever a tag
// answers a poll and let it decay over ~2s of silence.
typedef struct NfcScan NfcScan;

NfcScan* nfc_scan_alloc(void);
void nfc_scan_free(NfcScan* scan);

void nfc_scan_start(NfcScan* scan);
void nfc_scan_stop(NfcScan* scan);

// Call periodically (e.g. every 100ms).
uint8_t nfc_scan_poll_score(NfcScan* scan);
