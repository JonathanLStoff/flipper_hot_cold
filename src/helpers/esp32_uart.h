#pragma once

#include <furi.h>
#include <furi_hal.h>

// UART link to a stock ESP32 Marauder board plugged into the Flipper's
// GPIO header (pin 13 = Flipper TX -> ESP32 RX, pin 14 = Flipper RX ->
// ESP32 TX, GND <-> GND), running the unmodified justcallmekoko/
// ESP32Marauder firmware - see esp32_firmware/README.md for how to flash
// it. We don't ship or require any custom ESP32 code: this module is a
// client for Marauder's own serial CLI (115200 8N1, line-based, commands
// documented at https://github.com/justcallmekoko/ESP32Marauder/wiki/cli).
//
// WiFi only - most ESP32 Marauder boards (anything on an ESP32-S2, which
// is WiFi-only silicon) have no Bluetooth radio at all, so there's no
// `blescan` to drive on this board. Bluetooth is read from the Flipper's
// own radio instead - see helpers/ble_scan.c.
//
// Commands used (verified directly against CommandLine.cpp / WiFiScan.cpp
// in the ESP32Marauder source, since the wiki text lags the code in
// places):
//
//   channel                    - handshake: always echoes the current
//                                  channel number, even with no args.
//   channel -s <n>              - locks the radio to one channel. Sent
//                                  before `foxhunt -w` to guarantee it's
//                                  tuned to the target AP's real channel -
//                                  see the comment on esp32_uart_wifi_track_ap_start().
//   scanall                     - start continuous AP+station scanning
//                                  (always hops all channels).
//   list -a                      - dump the current AP list:
//                                    [<idx>][CH:<ch>] <essid> <rssi>
//                                    [<idx>][CH:<ch>] <essid> <rssi> (selected)
//                                  IMPORTANT: during `scanall`, an AP's
//                                  rssi here is a write-once value set
//                                  only when Marauder first discovers that
//                                  AP (verified against
//                                  apSnifferCallbackFull() in
//                                  WiFiScan.cpp - it only writes .rssi
//                                  when adding a brand new entry, never on
//                                  a later re-seen beacon). Re-requesting
//                                  `list -a` later does NOT give you a
//                                  fresh reading for an AP you already
//                                  know about - see the `foxhunt -w` entry
//                                  below for the thing that actually does.
//   list -c                      - dump stations grouped by AP:
//                                    [<ap_idx>] <essid> <rssi>:
//                                      [<sta_idx>] <mac>
//                                      [<sta_idx>] <mac> (selected)
//                                  Note there is NO per-station RSSI here -
//                                  Marauder just never prints one. That's
//                                  a hard protocol limit, not a parsing
//                                  gap on our side: a station's live
//                                  signal strength genuinely isn't
//                                  obtainable over this CLI.
//   foxhunt -w <idx>              - Marauder's own built-in "fox hunt":
//                                  selects AP <idx> itself (no need for a
//                                  separate `select -a` first - that
//                                  command *toggles* rather than sets, so
//                                  sending it here would actively risk
//                                  deselecting an already-selected AP).
//                                  Its own on-screen display only runs
//                                  inside `#ifdef HAS_SCREEN` code
//                                  (`WiFiScan::runFoxHunt()`), so on a
//                                  headless/no-display board build nothing
//                                  visible happens on the ESP32 side - but
//                                  the thing that actually matters for us
//                                  keeps working regardless: once an AP is
//                                  `.selected`, its sniffer callback
//                                  (`beaconSnifferCallback`,
//                                  `WIFI_SCAN_SIG_STREN` branch) starts
//                                  printing a live line every time a fresh
//                                  beacon changes that AP's RSSI by more
//                                  than +-1dBm:
//                                    <essid> RSSI: <rssi>
//                                  *This* line, not `list -a`, is what
//                                  actually drives a live tracking
//                                  reading - see esp32_uart_handle_line()'s
//                                  parse_foxhunt_rssi_line(). We also
//                                  don't trust the "(selected)" marker
//                                  `list -a` is supposed to add to the
//                                  tracked row - we match `list -a`'s
//                                  (stale, fallback-only) rows by index
//                                  instead, and the live stream by essid.
//   stopscan                     - stop whatever's running.
//
// Marauder has no BSSID field in `list -a`, which is why WiFi AP identity
// here is the AP's list index + SSID rather than its MAC.

#define ESP32_UART_BAUD 115200

typedef struct Esp32Uart Esp32Uart;

typedef struct {
    // true for a station/client row (from `list -c`), false for an
    // access point row (from `list -a`).
    bool is_client;

    // AP (!is_client):
    char selector[8]; // Marauder's `list -a` index, as text - pass straight to `foxhunt -w`
    uint8_t channel;

    // Client (is_client): `mac` is the station's own MAC; `name` is
    // reused to hold its *parent AP's* SSID instead.
    char mac[18];
    char name[33];

    int8_t rssi;
} Esp32Device;

// Fired once per discovered device while in discovery mode (device picker).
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

// ---------------------------------------------------------------- WiFi

// Starts `scanall`. Call esp32_uart_wifi_discovery_poll() periodically
// (e.g. every 2s) to request fresh `list -a`/`list -c` dumps - each row
// invokes the device callback (both APs and clients, mixed together).
void esp32_uart_wifi_discovery_start(Esp32Uart* uart, int channel_hint);
void esp32_uart_wifi_discovery_poll(Esp32Uart* uart);

// Locks the radio to `channel` (if > 0) and starts Marauder's own
// `foxhunt -w` on AP `selector` (a `list -a` index, `essid` its SSID -
// needed to match the live RSSI stream below, since that stream is keyed
// by essid rather than index). The rssi callback then fires live,
// pushed by the board itself as its sniffer sees fresh beacons for this
// AP (see the big comment above) - no polling needed for the reading
// itself. Call esp32_uart_wifi_track_poll() periodically anyway (e.g.
// every 2s) as a fallback/staleness check via `list -a`'s (write-once)
// snapshot. Also used to track a client "by proxy": since there's no real
// per-station RSSI (see above), tracking a client just means tracking
// its parent AP instead - callers resolve that AP's selector/essid/channel
// themselves and call this the same way.
void esp32_uart_wifi_track_ap_start(
    Esp32Uart* uart, const char* selector, const char* essid, uint8_t channel);
void esp32_uart_wifi_track_poll(Esp32Uart* uart);

// ---------------------------------------------------------------- shared

// Sends `stopscan`.
void esp32_uart_stop(Esp32Uart* uart);
