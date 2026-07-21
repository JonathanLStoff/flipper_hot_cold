#pragma once

#include <gui/view.h>
#include <stdint.h>
#include <stdbool.h>

// The "GO" screen: a big hot/cold number plus a proximity bar. Pure
// renderer - the Go scene owns the SignalSource, polls it on a timer, and
// pushes a prepared GoViewModel in here. Uses the View's built-in locking
// model since updates come from a timer callback, not the GUI thread.
typedef struct GoView GoView;

typedef struct {
    bool valid; // false until the first reading arrives
    bool is_dbm; // true: `value` is dBm. false: `value` is a 0-100 score.
    int32_t value;
    int32_t percent; // 0-100 "closeness" used for the bar + big number color/word
    bool below_threshold; // reading exists but hasn't met the configured minimum
    bool link_ok; // false if WiFi/Bluetooth and the ESP32 board isn't responding

    char type_name[16]; // "WiFi", "Bluetooth", "Sub-GHz", "Infrared", "RFID", "NFC"
    char config_summary[48]; // "Ch 6", "433.920 MHz", ..., or a copy of SignalReading.label
    char target_line[40]; // device name/mac, or the signal_source label
} GoViewModel;

GoView* go_view_alloc(void);
void go_view_free(GoView* go_view);
View* go_view_get_view(GoView* go_view);

void go_view_set_model(GoView* go_view, const GoViewModel* model);
