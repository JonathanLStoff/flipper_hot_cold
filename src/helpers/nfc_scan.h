#pragma once

#include <furi.h>
#include <stdint.h>

// Same idea as helpers/rfid_scan.h but for the 13.56MHz NFC front end:
// no continuous RSSI, so we bump a 0-100 "freshness" score whenever
// something answers and let it decay over ~2s of silence.
typedef struct NfcScan NfcScan;

// These name the thing being HUNTED, not the role the Flipper plays while
// hunting it - the same convention as every other option on the configure
// screen (Device, Channel, Frequency all name the target). They used to be
// named for the Flipper's role, which meant picking "Reader" got you the
// card finder and vice versa: exactly backwards from the screen you're
// standing in front of.
typedef enum {
    // Find a passive tag/card. The Flipper acts as a reader to do it, same
    // as the stock NFC app's read screen. Covers every protocol the
    // firmware supports (ISO14443-3A/3B, ISO15693, FeliCa, ...), not just
    // one - see the NfcScanner note in nfc_scan.c.
    NfcScanModeCard,
    // Find a *reader* - e.g. a phone that's actively polling for a card
    // (like when it's sitting in a tap-to-pay UI), or a terminal. Neither
    // ever shows up under Card mode, since two readers facing each other
    // don't see one another. The Flipper listens for their 13.56MHz carrier
    // on the hardware's external field detector: protocol-agnostic, and it
    // transmits nothing at all. See the big comment in nfc_scan.c.
    NfcScanModeReader,
} NfcScanMode;

NfcScan* nfc_scan_alloc(void);
void nfc_scan_free(NfcScan* scan);

void nfc_scan_start(NfcScan* scan, NfcScanMode mode);
void nfc_scan_stop(NfcScan* scan);

// False if the scan never got off the ground - when hunting a reader the
// NFC hardware may already be held by something else, and a permanent 0%
// would read as "nothing nearby" rather than "not actually listening".
bool nfc_scan_is_running(NfcScan* scan);

// Call periodically (e.g. every 100ms).
uint8_t nfc_scan_poll_score(NfcScan* scan);
