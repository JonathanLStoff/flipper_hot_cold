#pragma once

#include <furi.h>
#include <furi_hal.h>
#include "wireless_type.h"

// UART link to a stock ESP32 Marauder board plugged into the Flipper's
// GPIO header (pin 13 = Flipper TX -> ESP32 RX, pin 14 = Flipper RX ->
// ESP32 TX, GND <-> GND), running the unmodified justcallmekoko/
// ESP32Marauder firmware - see esp32_firmware/README.md for how to flash
// it. We don't ship or require any custom ESP32 code: this module is a
// client for Marauder's own serial CLI (115200 8N1, line-based, commands
// documented at https://github.com/justcallmekoko/ESP32Marauder/wiki/cli).
//
// WiFi only - Bluetooth uses the Flipper's own radio instead (see
// helpers/ble_scan.h) since stock firmware has no BLE central/scan API,
// so there was nothing for Marauder's `blescan` to buy us there.
//
// Commands used (verified against CommandLine.cpp / WiFiScan.cpp in the
// ESP32Marauder source, since the wiki text lags the code in places):
//
//   channel                    - handshake: always echoes the current
//                                  channel number, even with no args.
//   channel -s <n>              - best-effort channel hint. NOTE: Marauder's
//                                  own background scan loop re-hops
//                                  channels regardless during `scanall`, so
//                                  this only biases the *first* channel
//                                  used, it is not a hard restriction.
//   scanall                     - start continuous AP+station scanning
//                                  (always hops all channels).
//   list -a                      - dump the current AP list:
//                                    [<idx>][CH:<ch>] <essid> <rssi>
//                                    [<idx>][CH:<ch>] <essid> <rssi> (selected)
//   foxhunt -w <idx>              - Marauder's own built-in "fox hunt":
//                                  selects AP <idx> itself (no need for a
//                                  separate `select -a` first - that
//                                  command *toggles* rather than sets, so
//                                  sending it here would actually risk
//                                  deselecting an already-selected AP),
//                                  locks to its channel, and keeps its
//                                  RSSI updated in the background (its
//                                  live number only goes to Marauder's own
//                                  screen, not serial - we still read it
//                                  back with `list -a`, throttled to once
//                                  every couple of seconds so we don't
//                                  flood the link - see signal_source.c).
//   stopscan                     - stop whatever's running.
//
// Marauder has no BSSID field in `list -a`, which is why WiFi device
// identity here is the AP's list index + SSID rather than its MAC - see
// helpers/wireless_type.h.

#define ESP32_UART_BAUD 115200

typedef struct Esp32Uart Esp32Uart;

typedef struct {
    // Marauder's own `list -a` index for this AP, as text (pass straight
    // back to `foxhunt -w`).
    char selector[8];
    char name[33]; // SSID - may be empty for a hidden network
    int8_t rssi;
    uint8_t channel;
} Esp32Device;

// Fired once per discovered AP while in "discovery" mode (device picker).
typedef void (*Esp32DeviceCallback)(const Esp32Device* device, void* context);

// Fired with a fresh reading each time the current tracking target's RSSI
// is seen again, while in "track" mode (Go screen).
typedef void (*Esp32RssiCallback)(int8_t rssi, void* context);

Esp32Uart* esp32_uart_alloc(void);
void esp32_uart_free(Esp32Uart* uart);

void esp32_uart_set_device_callback(Esp32Uart* uart, Esp32DeviceCallback cb, void* context);
void esp32_uart_set_rssi_callback(Esp32Uart* uart, Esp32RssiCallback cb, void* context);

// Sends "channel" and gives the board up to `timeout_ms` to echo a
// channel number back - Marauder has no explicit ping, but this command
// is a side-effect-free no-op we can use as one.
bool esp32_uart_ping(Esp32Uart* uart, uint32_t timeout_ms);

// Starts `scanall`. Call esp32_uart_wifi_discovery_poll() periodically
// (e.g. every 2s) to request a fresh `list -a` dump - each row invokes
// the device callback.
void esp32_uart_wifi_discovery_start(Esp32Uart* uart, int channel_hint);
void esp32_uart_wifi_discovery_poll(Esp32Uart* uart);

// Selects AP `selector` (a `list -a` index) and starts Marauder's own
// `foxhunt -w` mode. Call esp32_uart_wifi_track_poll() periodically
// (e.g. every 2s) to request `list -a` and read back the selected row's
// live RSSI via the rssi callback.
void esp32_uart_wifi_track_start(Esp32Uart* uart, const char* selector, int channel_hint);
void esp32_uart_wifi_track_poll(Esp32Uart* uart);

// Sends `stopscan`.
void esp32_uart_stop(Esp32Uart* uart);
