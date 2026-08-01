#pragma once

#include <furi.h>
#include "wireless_type.h"
#include "esp32_uart.h"
#include "nfc_scan.h"

// Unifies all six radio types behind one poll()-style interface so the Go
// scene/view doesn't need to know which one is active.
typedef struct SignalSource SignalSource;

typedef struct {
    WirelessType type;
    char target_selector[8]; // WiFi only: Marauder `list -a` index of the AP to track
    char target_name[33]; // WiFi SSID (shown on the GO screen)
    // WiFi: the AP's actual channel - a hard lock (see esp32_uart_wifi_track_ap_start()).
    // Bluetooth: 37/38/39, or 0 to hop all three (see helpers/ble_scan.h).
    int channel;
    uint32_t frequency; // SubGHz Hz: 0 means "All"
    IrMode ir_mode; // Infrared only
    NfcScanMode nfc_mode; // NFC only
} SignalSourceConfig;

typedef struct {
    bool valid; // false until the first reading comes in
    bool is_dbm; // true: `value` is dBm RSSI. false: `value` is a 0-100 score.
    int32_t value;
    char label[48]; // e.g. target mac, current frequency, "listening..."
} SignalReading;

// `esp32` may be NULL if the type in use never needs it (still fine to
// pass a shared instance in - it's simply unused for non-wifi/bt types).
SignalSource* signal_source_alloc(Esp32Uart* esp32);
void signal_source_free(SignalSource* source);

void signal_source_start(SignalSource* source, const SignalSourceConfig* config);
void signal_source_stop(SignalSource* source);

// Call this from the Go view's periodic timer (recommended ~100ms). For
// WiFi this also drives the once-per-second `list -a` re-request; the
// reading it returns is always the freshest one the board has given us,
// not a copy taken at the last request.
SignalReading signal_source_poll(SignalSource* source);

// WiFi only (false for everything else, and while stopped): true once
// Marauder's live fox-hunt RSSI stream has been silent long enough that
// tracking clearly isn't running - either it never took, or it died
// mid-session. Note this is deliberately NOT the same question as
// `!reading.valid`: `list -a` keeps handing back a write-once RSSI that
// looks like a perfectly valid reading long after fox-hunt has stopped
// updating it, so a screen full of "valid" numbers can still be stale.
bool signal_source_wifi_stream_stalled(SignalSource* source);

// Re-issues `foxhunt -w` for the current target without tearing the
// session down - call when signal_source_wifi_stream_stalled() goes true.
// Keeps the last known reading on screen rather than blanking it.
void signal_source_wifi_retry_tracking(SignalSource* source);
