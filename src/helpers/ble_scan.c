#include "ble_scan.h"
#include <furi_hal_bt.h>
#include <stdlib.h>

// NOTE: furi_hal_bt_start_rx()/stop_rx() put the radio into raw
// direct-test-mode RX, which is a different mode than the GAP/advertising
// stack normal BLE use goes through. If the system Bluetooth service is
// mid-connection (e.g. paired with a phone) when this runs, expect that
// connection to drop while tracking is active - it comes back once
// ble_scan_stop() releases the radio.

const uint8_t ble_scan_channels[] = {37, 38, 39};
const size_t ble_scan_channel_count = sizeof(ble_scan_channels) / sizeof(ble_scan_channels[0]);

struct BleScan {
    bool hop_all;
    size_t hop_index;
    uint8_t current_channel;
    uint32_t poll_count;
    bool running;
};

BleScan* ble_scan_alloc(void) {
    BleScan* scan = malloc(sizeof(BleScan));
    scan->hop_all = false;
    scan->hop_index = 0;
    scan->current_channel = ble_scan_channels[0];
    scan->poll_count = 0;
    scan->running = false;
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
    scan->hop_all = (channel <= 0);
    scan->hop_index = 0;
    scan->poll_count = 0;
    scan->running = true;

    furi_hal_bt_start_rx(scan->hop_all ? ble_scan_channels[0] : (uint8_t)channel);
    scan->current_channel = scan->hop_all ? ble_scan_channels[0] : (uint8_t)channel;
}

void ble_scan_stop(BleScan* scan) {
    if(!scan->running) return;
    furi_hal_bt_stop_rx();
    scan->running = false;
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

    return furi_hal_bt_get_rssi();
}

uint8_t ble_scan_current_channel(BleScan* scan) {
    return scan->current_channel;
}
