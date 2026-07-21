#pragma once

#include <furi.h>
#include <stdint.h>
#include <stddef.h>

// Thin wrapper around the Flipper's built-in CC1101 for a simple RSSI
// sweep - the same technique the stock "Frequency Analyzer" app uses:
// park the radio in wide-open OOK RX on one frequency and read its RSSI
// register. No demodulation/decoding, just "is there energy here".
typedef struct SubghzScan SubghzScan;

// Common Sub-GHz ISM frequencies (Hz) used for the "select a frequency"
// config option and for hopping when the user picks "All".
extern const uint32_t subghz_scan_preset_frequencies[];
extern const size_t subghz_scan_preset_frequency_count;

SubghzScan* subghz_scan_alloc(void);
void subghz_scan_free(SubghzScan* scan);

// frequency_hz == 0 means "All" - hop across subghz_scan_preset_frequencies.
void subghz_scan_start(SubghzScan* scan, uint32_t frequency_hz);
void subghz_scan_stop(SubghzScan* scan);

// Call periodically (e.g. every 100ms). Handles channel hopping
// internally when started in "All" mode. Returns RSSI in dBm.
float subghz_scan_poll_rssi(SubghzScan* scan);
uint32_t subghz_scan_current_frequency(SubghzScan* scan);
