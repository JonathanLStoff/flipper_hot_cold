#pragma once

#include <furi.h>
#include <stdint.h>
#include <stddef.h>

// Native BLE proximity meter using the Flipper's own STM32WB55 radio -
// no ESP32 needed. Stock firmware has no public central/scan API (it only
// exposes peripheral/advertising for pairing with a phone), so this can't
// identify individual devices by MAC/name the way WiFi tracking does. It
// parks the radio in raw RX on one BLE advertising channel via
// `furi_hal_bt_start_rx()` (the same documented radio-test primitive used
// for RF certification) and reads back `furi_hal_bt_get_rssi()` - an
// undecoded "how much BLE energy is on this channel" reading, same
// technique as helpers/subghz_scan.c for Sub-GHz.
typedef struct BleScan BleScan;

// The three BLE advertising channels (indices 37/38/39, i.e. 2402/2426/2480MHz).
extern const uint8_t ble_scan_channels[];
extern const size_t ble_scan_channel_count;

BleScan* ble_scan_alloc(void);
void ble_scan_free(BleScan* scan);

// channel <= 0 means "All" - hop across ble_scan_channels. Otherwise pass
// one of 37/38/39 directly to park on just that channel.
void ble_scan_start(BleScan* scan, int channel);
void ble_scan_stop(BleScan* scan);

// Call periodically (e.g. every 100ms). Handles channel hopping
// internally when started in "All" mode. Returns RSSI in dBm.
float ble_scan_poll_rssi(BleScan* scan);
uint8_t ble_scan_current_channel(BleScan* scan);
