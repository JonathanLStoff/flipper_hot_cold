#pragma once

#include <furi.h>
#include <stdint.h>

// Same idea as helpers/rfid_scan.h but for the 13.56MHz NFC front end:
// no continuous RSSI, so we bump a 0-100 "freshness" score whenever
// something answers and let it decay over ~2s of silence.
typedef struct NfcScan NfcScan;

typedef enum {
    // "Client": act as a reader, same as the stock NFC app's read screen
    // - detects a passive tag/card held up to the Flipper. Covers every
    // protocol the firmware supports (ISO14443-3A/3B, ISO15693, FeliCa,
    // ...), not just one - see the NfcScanner note in nfc_scan.c.
    NfcScanModeReader,
    // "Server": emulate a card so a *reader* can detect the Flipper -
    // e.g. a phone that's actively polling for a card (like when it's
    // sitting in a tap-to-pay UI) will never show up under Reader mode,
    // since two readers facing each other don't see one another - only a
    // reader talking to an emulated card does. See the big comment in
    // nfc_scan.c for what's actually emulated and why.
    NfcScanModeCard,
} NfcScanMode;

NfcScan* nfc_scan_alloc(void);
void nfc_scan_free(NfcScan* scan);

void nfc_scan_start(NfcScan* scan, NfcScanMode mode);
void nfc_scan_stop(NfcScan* scan);

// Call periodically (e.g. every 100ms).
uint8_t nfc_scan_poll_score(NfcScan* scan);
