#pragma once

#include <stdint.h>
#include <stdbool.h>

// The six trackable radio types, in menu order.
typedef enum {
    WirelessTypeWifi,
    WirelessTypeBluetooth,
    WirelessTypeSubGhz,
    WirelessTypeInfrared,
    WirelessTypeRfid,
    WirelessTypeNfc,
    WirelessTypeCount,
} WirelessType;

// WiFi is scanned over UART by the ESP32 Marauder board (Flipper has no
// WiFi radio of its own). Bluetooth, Sub-GHz, Infrared, RFID, and NFC all
// use the Flipper's own radios - see helpers/ble_scan.h for why Bluetooth
// doesn't go through the ESP32 too (stock firmware has no BLE
// central/scan API, so Marauder's `blescan` had nothing to plug into on
// the Flipper side).
static inline bool wireless_type_needs_esp32(WirelessType type) {
    return type == WirelessTypeWifi;
}

// WiFi/Bluetooth/SubGHz produce a real RSSI in dBm. IR/RFID/NFC don't have
// a meaningful continuous signal strength (they're short-range,
// presence/absence radios), so we fake a 0-100 "closeness" score for them
// instead - see helpers/signal_source.h.
static inline bool wireless_type_has_dbm_rssi(WirelessType type) {
    return type == WirelessTypeWifi || type == WirelessTypeBluetooth ||
           type == WirelessTypeSubGhz;
}

// WiFi only - Bluetooth's native RSSI meter (helpers/ble_scan.h) can't
// identify individual devices, only "how much BLE activity is on this
// channel", so there's no device list to pick from.
static inline bool wireless_type_has_device_target(WirelessType type) {
    return type == WirelessTypeWifi;
}

// WiFi: a best-effort hint, not a hard restriction - Marauder's own
// `scanall` background loop re-hops channels regardless of `channel -s`;
// see the comment at the top of helpers/esp32_uart.h.
// Bluetooth: a real, hard restriction - helpers/ble_scan.h parks the
// Flipper's own radio on exactly one of the 3 BLE advertising channels
// (or hops all 3 for "All").
static inline bool wireless_type_has_channel(WirelessType type) {
    return type == WirelessTypeWifi || type == WirelessTypeBluetooth;
}

static inline bool wireless_type_has_frequency(WirelessType type) {
    return type == WirelessTypeSubGhz;
}

static inline bool wireless_type_has_ir_mode(WirelessType type) {
    return type == WirelessTypeInfrared;
}

// RFID / NFC: per the spec, no target-config options at all.
static inline bool wireless_type_has_no_target_options(WirelessType type) {
    return type == WirelessTypeRfid || type == WirelessTypeNfc;
}

typedef enum {
    IrModeData, // only trigger on a fully decoded IR protocol message
    IrModeAll, // trigger on any raw IR activity at all
} IrMode;

extern const char* const wireless_type_names[WirelessTypeCount];
extern const char* const wireless_type_names_short[WirelessTypeCount];
