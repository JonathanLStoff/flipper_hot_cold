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
    WirelessTypeCableFinder,
    WirelessTypeCount,
} WirelessType;

// WiFi is scanned over UART by the ESP32 Marauder board (Flipper has no
// WiFi radio of its own; most Marauder boards also have no Bluetooth
// radio at all, so Bluetooth can't ride along on the same board - see
// helpers/ble_scan.c). Sub-GHz, Infrared, RFID, and NFC use the Flipper's
// own radios.
static inline bool wireless_type_needs_esp32(WirelessType type) {
    return type == WirelessTypeWifi;
}

// WiFi/Bluetooth/SubGHz produce a real RSSI in dBm. IR/RFID/NFC don't have
// a meaningful continuous signal strength (they're short-range,
// presence/absence radios), so we fake a 0-100 "closeness" score for them
// instead - see helpers/signal_source.h.
static inline bool wireless_type_has_dbm_rssi(WirelessType type) {
    return type == WirelessTypeWifi || type == WirelessTypeBluetooth ||
           type == WirelessTypeSubGhz || type == WirelessTypeCableFinder;
}

// WiFi only: Bluetooth's reading comes from the Flipper's own radio in
// raw Direct Test Mode (see helpers/ble_scan.c), which only ever reports
// "how much energy is on this channel" - there's no way to attribute that
// to one specific device, so no device picker for it.
static inline bool wireless_type_has_device_target(WirelessType type) {
    return type == WirelessTypeWifi;
}

// WiFi: a best-effort hint, not a hard restriction - Marauder's own
// `scanall` background loop re-hops channels regardless of `channel -s`;
// see the comment at the top of helpers/esp32_uart.h. Bluetooth: a real,
// hard restriction - the Flipper's own radio can only listen on one of
// the 3 BLE advertising channels (37/38/39) at a time in test mode.
static inline bool wireless_type_has_channel(WirelessType type) {
    return type == WirelessTypeWifi || type == WirelessTypeBluetooth;
}

static inline bool wireless_type_has_frequency(WirelessType type) {
    return type == WirelessTypeSubGhz;
}

static inline bool wireless_type_has_ir_mode(WirelessType type) {
    return type == WirelessTypeInfrared;
}

// NFC only: Reader (detect a passive tag/card - the default) or Card
// (emulate one, so a *reader* - e.g. a phone polling for a card - can
// detect the Flipper instead). See the big comment in helpers/nfc_scan.c.
static inline bool wireless_type_has_nfc_mode(WirelessType type) {
    return type == WirelessTypeNfc;
}

// RFID: per the spec, no target-config options at all.
static inline bool wireless_type_has_no_target_options(WirelessType type) {
    return type == WirelessTypeRfid;
}

typedef enum {
    IrModeData, // only trigger on a fully decoded IR protocol message
    IrModeAll, // trigger on any raw IR activity at all
} IrMode;

extern const char* const wireless_type_names[WirelessTypeCount];
extern const char* const wireless_type_names_short[WirelessTypeCount];
