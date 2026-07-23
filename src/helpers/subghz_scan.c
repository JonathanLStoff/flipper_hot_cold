#include "subghz_scan.h"
#include "applog.h"
#include <furi_hal_subghz.h>
#include <lib/subghz/devices/cc1101_configs.h>
#include <stdlib.h>

// This uses the classic `furi_hal_subghz_*` API (the same one the stock
// "Frequency Analyzer" app is built on) with the wide-open OOK preset -
// we're not decoding anything, just reading raw RSSI off the CC1101.
// Some firmware forks have migrated Sub-GHz access to the newer
// `subghz_devices_*` abstraction (to support external CC1101 modules); if
// `ufbt build` fails here on your firmware version, swap
// `furi_hal_subghz_load_custom_preset` / `furi_hal_subghz_set_frequency_and_path`
// / `furi_hal_subghz_rx` / `furi_hal_subghz_get_rssi` for the
// `subghz_devices_*` equivalents - the rest of this file (hopping/polling
// logic) stays the same.

const uint32_t subghz_scan_preset_frequencies[] = {
    300000000,
    303875000,
    304250000,
    310000000,
    315000000,
    318000000,
    390000000,
    418000000,
    433075000,
    433420000,
    433920000, // most common - garage doors, weather stations, etc.
    434420000,
    434775000,
    438900000,
    868350000,
    915000000,
};
const size_t subghz_scan_preset_frequency_count =
    sizeof(subghz_scan_preset_frequencies) / sizeof(subghz_scan_preset_frequencies[0]);

struct SubghzScan {
    bool hop_all;
    size_t hop_index;
    uint32_t current_frequency;
    uint32_t poll_count;
    bool running;
};

SubghzScan* subghz_scan_alloc(void) {
    SubghzScan* scan = malloc(sizeof(SubghzScan));
    scan->hop_all = false;
    scan->hop_index = 0;
    scan->current_frequency = subghz_scan_preset_frequencies[0];
    scan->poll_count = 0;
    scan->running = false;
    return scan;
}

void subghz_scan_free(SubghzScan* scan) {
    if(scan->running) subghz_scan_stop(scan);
    free(scan);
}

static void subghz_scan_tune(SubghzScan* scan, uint32_t frequency_hz) {
    scan->current_frequency = frequency_hz;
    furi_hal_subghz_idle();
    furi_hal_subghz_set_frequency_and_path(frequency_hz);
    furi_hal_subghz_flush_rx();
    furi_hal_subghz_rx();
}

void subghz_scan_start(SubghzScan* scan, uint32_t frequency_hz) {
    applog("subghz_scan_start: frequency_hz=%lu", (unsigned long)frequency_hz);
    furi_hal_subghz_reset();
    furi_hal_subghz_idle();
    furi_hal_subghz_load_custom_preset(subghz_device_cc1101_preset_ook_650khz_async_regs);

    scan->hop_all = (frequency_hz == 0);
    scan->hop_index = 0;
    scan->poll_count = 0;
    scan->running = true;

    subghz_scan_tune(scan, scan->hop_all ? subghz_scan_preset_frequencies[0] : frequency_hz);
}

void subghz_scan_stop(SubghzScan* scan) {
    if(!scan->running) return;
    applog("subghz_scan_stop");
    furi_hal_subghz_idle();
    furi_hal_subghz_sleep();
    scan->running = false;
}

float subghz_scan_poll_rssi(SubghzScan* scan) {
    if(!scan->running) return -127.0f;

    scan->poll_count++;
    // Hop every ~300ms (assuming ~100ms poll rate) so a hit is visible
    // long enough to register, but "All" still sweeps fast.
    if(scan->hop_all && (scan->poll_count % 3 == 0)) {
        scan->hop_index = (scan->hop_index + 1) % subghz_scan_preset_frequency_count;
        subghz_scan_tune(scan, subghz_scan_preset_frequencies[scan->hop_index]);
    }

    return furi_hal_subghz_get_rssi();
}

uint32_t subghz_scan_current_frequency(SubghzScan* scan) {
    return scan->current_frequency;
}
