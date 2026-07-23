#include "ble_scan.h"
#include "applog.h"
#include <furi_hal_bt.h>
#include <stdlib.h>

// furi_hal_bt_start_rx()/stop_rx() put the radio into raw Direct Test Mode
// RX (the same HCI test commands used for RF certification), a different
// mode than the GAP/advertising stack normal BLE use goes through - not a
// real device scan, just "how much energy is on this channel right now".
// There's no public FAP-callable API for an actual GAP central/observer
// scan (the functions that would do that - hci_send_req, gap_init,
// ble_glue_start - are all explicitly marked private/unexported in the
// SDK's own api_symbols.csv, and the struct types they'd need aren't in
// any public header either), so this raw-energy reading is the ceiling of
// what's reachable from an external app on stock firmware.
//
// An earlier attempt at this read a flat 0.0 dBm on every poll, every
// time. Root-caused against the real firmware source
// (targets/f7/furi_hal/furi_hal_bt.c): furi_hal_bt_get_rssi() returns
// exactly 0.0f *only* when the underlying aci_hal_read_raw_rssi() call
// fails - a genuine "no signal" reading comes back as -127.0 instead. A
// flat, unchanging 0.0 means the DTM command itself never actually
// started. Two concrete causes for that, both addressed here:
//
//   1. furi_hal_bt_start_rx()/get_rssi() need the "Full" BLE stack loaded
//      on the radio coprocessor - furi_hal_bt_is_testing_supported()
//      reports this. The "Light" stack (what ships by default, since it's
//      smaller/leaner for a peripheral-only GATT role) doesn't implement
//      the HCI test commands at all; switching stacks is a firmware-level
//      operation on the coprocessor, not something this app can do, so if
//      unsupported we say so up front instead of polling forever.
//   2. Every call into the radio coprocessor needs furi_hal_bt_lock_core2()
//      held first - the previous attempt never took this lock, so its
//      start_rx command could race with the system BT service's own
//      background HCI traffic (battery level updates, connection
//      keepalives) and simply get lost.
//
// Even with both fixed, this is still raw channel energy, not per-device:
// there's no way to attribute a reading to a specific MAC/name, so unlike
// WiFi there's no device picker for Bluetooth - see wireless_type.h.

const uint8_t ble_scan_channels[] = {37, 38, 39};
const size_t ble_scan_channel_count = sizeof(ble_scan_channels) / sizeof(ble_scan_channels[0]);

struct BleScan {
    bool supported;
    bool core2_locked;
    bool hop_all;
    size_t hop_index;
    uint8_t current_channel;
    uint32_t poll_count;
    bool running;
};

bool ble_scan_is_supported(void) {
    return furi_hal_bt_is_testing_supported();
}

BleScan* ble_scan_alloc(void) {
    BleScan* scan = malloc(sizeof(BleScan));
    scan->supported = furi_hal_bt_is_testing_supported();
    scan->core2_locked = false;
    scan->hop_all = false;
    scan->hop_index = 0;
    scan->current_channel = ble_scan_channels[0];
    scan->poll_count = 0;
    scan->running = false;
    applog("ble_scan_alloc: is_testing_supported=%d", scan->supported);
    return scan;
}

void ble_scan_free(BleScan* scan) {
    if(scan->running) ble_scan_stop(scan);
    free(scan);
}

static void ble_scan_tune(BleScan* scan, uint8_t channel) {
    scan->current_channel = channel;
    furi_hal_bt_stop_rx();
    furi_hal_bt_start_rx(channel);
}

void ble_scan_start(BleScan* scan, int channel) {
    applog("ble_scan_start: channel=%d supported=%d", channel, scan->supported);
    if(!scan->supported) return;

    scan->hop_all = (channel <= 0);
    scan->hop_index = 0;
    scan->poll_count = 0;

    furi_hal_bt_lock_core2();
    scan->core2_locked = true;
    scan->running = true;

    uint8_t start_channel = scan->hop_all ? ble_scan_channels[0] : (uint8_t)channel;
    scan->current_channel = start_channel;
    furi_hal_bt_start_rx(start_channel);
}

void ble_scan_stop(BleScan* scan) {
    if(!scan->running) return;
    applog("ble_scan_stop");
    furi_hal_bt_stop_rx();
    scan->running = false;
    if(scan->core2_locked) {
        furi_hal_bt_unlock_core2();
        scan->core2_locked = false;
    }
}

float ble_scan_poll_rssi(BleScan* scan) {
    if(!scan->running) return -127.0f;

    scan->poll_count++;
    // Hop every ~300ms (assuming ~100ms poll rate), same cadence as
    // subghz_scan's "All" mode.
    if(scan->hop_all && (scan->poll_count % 3 == 0)) {
        scan->hop_index = (scan->hop_index + 1) % ble_scan_channel_count;
        ble_scan_tune(scan, ble_scan_channels[scan->hop_index]);
    }

    float rssi = furi_hal_bt_get_rssi();
    if(scan->poll_count <= 5 || (scan->poll_count % 20) == 0) {
        applog("ble_scan_poll_rssi: channel=%u rssi=%.1f", scan->current_channel, (double)rssi);
    }
    return rssi;
}

uint8_t ble_scan_current_channel(BleScan* scan) {
    return scan->current_channel;
}
