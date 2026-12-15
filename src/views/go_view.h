#pragma once

#include <gui/view.h>
#include <input/input.h>
#include <stdint.h>
#include <stdbool.h>

typedef bool (*GoViewInputCallback)(InputEvent* event, void* context);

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
    bool link_ok; // false if the radio needed for this type isn't usable - see link_error_*
    // Shown full-screen instead of a reading when link_ok is false. Left
    // empty, go_view falls back to a generic "no link" message.
    char link_error_title[24];
    char link_error_detail[32];

    char type_name[16]; // "WiFi", "Bluetooth", "Sub-GHz", "Infrared", "RFID", "NFC"
    // Main header text (right after type_name): what's being tracked -
    // the target device's name/mac for WiFi, "433.920 MHz" for Sub-GHz,
    // "Data"/"All" for Infrared, or a copy of SignalReading.label.
    char config_summary[48];
    char corner_text[8]; // small top-right label, e.g. "Ch 6" - left empty for most types, not enough room for much

    // Sub-GHz coax tracer HUD extras
    bool show_coax_hud;
    int32_t peak_dbm;
    int32_t floor_dbm;
    bool pulse_detected;
    bool muted;
    bool is_cable_finder;
    bool touch_detected;
} GoViewModel;

GoView* go_view_alloc(void);
void go_view_free(GoView* go_view);
View* go_view_get_view(GoView* go_view);

void go_view_set_model(GoView* go_view, const GoViewModel* model);
void go_view_set_input_callback(GoView* go_view, GoViewInputCallback callback, void* context);
