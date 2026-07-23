#pragma once

#include <furi.h>

// Reads raw BLE channel activity via the Flipper's own radio, in Direct
// Test Mode RX - see the big comment at the top of ble_scan.c for why this
// exists and what it actually can/can't do.
typedef struct BleScan BleScan;

// True if the currently-loaded BLE radio stack supports test-mode RX/RSSI
// at all (furi_hal_bt_is_testing_supported() - requires the "Full" stack,
// not the "Light" stack most Flippers ship with by default). Cheap enough
// to call before even allocating a BleScan, so callers can show a clear
// "not supported" message instead of silently sitting at a flat reading.
bool ble_scan_is_supported(void);

BleScan* ble_scan_alloc(void);
void ble_scan_free(BleScan* scan);

// channel: 37/38/39, or <= 0 to hop all three.
void ble_scan_start(BleScan* scan, int channel);
void ble_scan_stop(BleScan* scan);

// Returns -127.0 (treated as "no signal") if scanning isn't running, or if
// the stack doesn't support test mode at all - see ble_scan_is_supported().
float ble_scan_poll_rssi(BleScan* scan);
uint8_t ble_scan_current_channel(BleScan* scan);
