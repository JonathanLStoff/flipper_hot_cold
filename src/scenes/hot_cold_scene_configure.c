#include "../hot_cold_i.h"
#include "../helpers/subghz_scan.h"
#include <notification/notification_messages.h>
#include <stdio.h>
#include <string.h>

// One VariableItemList screen whose visible rows change with
// app->wireless_type: Device+Channel for WiFi, Channel only for Bluetooth
// (its raw-RX reading can't identify a device to put in a picker - see
// helpers/ble_scan.c), Frequency for Sub-GHz, IR Mode for Infrared, NFC
// Mode for NFC, nothing extra for RFID - then Minimum Signal, Sound, and
// GO rows are always present.

typedef enum {
    ConfigureRowCableDetails,
    ConfigureRowDevice,
    ConfigureRowChannel,
    ConfigureRowFrequency,
    ConfigureRowIrMode,
    ConfigureRowNfcMode,
    ConfigureRowMinSignal,
    ConfigureRowSound,
    ConfigureRowGo,
    ConfigureRowCount,
} ConfigureRow;

// Maps the Nth item actually added to the list back to its ConfigureRow,
// since the set of rows depends on wireless_type. Scenes are effectively
// single-instance, so file-scope state here is safe.
static ConfigureRow configure_row_map[ConfigureRowCount];
static size_t configure_row_map_count;
static bool showing_cable_details = false;

static const char* kCableFinderDetails =
    "CABLE FINDER SETUP\n"
    "==================\n"
    "1) 433.920 MHz ANTENNA:\n"
    "Wire the coax GROUND\n"
    "(outer shield/braid) to\n"
    "the CENTER POLE (inside)\n"
    "of the 433.920 MHz CC1101\n"
    "antenna, and coax inner\n"
    "core to RF ground.\n"
    "Locked to 433.92 MHz,\n"
    "min floor = -75 dBm.\n\n"
    "2) TOUCH CHECK (GPIO 17):\n"
    "Uses GPIO Pin 17 (1W),\n"
    "which is the CENTER nub\n"
    "of the 3 outside pogo\n"
    "nubs on the Flipper:\n\n"
    "  (o)    [O]    (o)\n"
    "  GND   PIN17   GND\n"
    "         ^^^\n"
    "   USE CENTER NUB!\n\n"
    "Touch the center nub (or\n"
    "GPIO 17 probe) to the\n"
    "cable's shield/ground.\n"
    "Triggers CABLE TOUCH!\n"
    "only when it touches the\n"
    "matching 433.92 MHz run.\n";

static void configure_update_device_text(HotColdApp* app, VariableItem* item) {
    if(!app->target_selected) {
        variable_item_set_current_value_text(item, "<Select>");
        return;
    }

    char text[64];
    const char* ap_name = app->target_name[0] != '\0' ? app->target_name : "(hidden network)";
    if(app->target_is_client) {
        // Tracking is always AP-based under the hood (see esp32_uart.h) -
        // make that visible here so it's not surprising on the GO screen.
        snprintf(text, sizeof(text), "%s (via %s)", ap_name, app->target_mac);
    } else {
        snprintf(text, sizeof(text), "%s", ap_name);
    }
    variable_item_set_current_value_text(item, text);
}

// WiFi: 1-14 or All - best-effort, sent to the ESP32 as `channel -s <n>`,
// but Marauder's own `scanall` background loop re-hops channels
// regardless, so this only biases the starting channel (see
// helpers/esp32_uart.h). Bluetooth: 37/38/39 or All - a real, hard
// restriction, since helpers/ble_scan.h parks the Flipper's own radio on
// exactly one BLE advertising channel at a time.
static const uint8_t bt_channels[] = {37, 38, 39};

static void configure_channel_changed(VariableItem* item) {
    HotColdApp* app = variable_item_get_context(item);
    uint8_t index = variable_item_get_current_value_index(item);
    bool is_bt = app->wireless_type == WirelessTypeBluetooth;

    if(index == 0) {
        app->channel = 0;
        variable_item_set_current_value_text(item, "All");
    } else {
        app->channel = is_bt ? bt_channels[index - 1] : index;
        char buf[8];
        snprintf(buf, sizeof(buf), "%d", app->channel);
        variable_item_set_current_value_text(item, buf);
    }
}

static void configure_frequency_changed(VariableItem* item) {
    HotColdApp* app = variable_item_get_context(item);
    uint8_t index = variable_item_get_current_value_index(item);

    if(index == 0) {
        app->frequency = 0;
        variable_item_set_current_value_text(item, "All");
    } else {
        uint32_t freq = subghz_scan_preset_frequencies[index - 1];
        app->frequency = freq;
        char buf[16];
        snprintf(buf, sizeof(buf), "%lu.%03lu", (unsigned long)(freq / 1000000), (unsigned long)((freq / 1000) % 1000));
        variable_item_set_current_value_text(item, buf);
    }
}

static void configure_ir_mode_changed(VariableItem* item) {
    HotColdApp* app = variable_item_get_context(item);
    uint8_t index = variable_item_get_current_value_index(item);
    app->ir_mode = (index == 0) ? IrModeData : IrModeAll;
    variable_item_set_current_value_text(item, app->ir_mode == IrModeData ? "Data" : "All");
}

static void configure_nfc_mode_changed(VariableItem* item) {
    HotColdApp* app = variable_item_get_context(item);
    uint8_t index = variable_item_get_current_value_index(item);
    // The label names what's being hunted, so "Card" is the mode that finds
    // cards - see the NfcScanMode comment in helpers/nfc_scan.h.
    app->nfc_mode = (index == 0) ? NfcScanModeCard : NfcScanModeReader;
    variable_item_set_current_value_text(item, app->nfc_mode == NfcScanModeCard ? "Card" : "Reader");
}

static void configure_min_signal_changed(VariableItem* item) {
    HotColdApp* app = variable_item_get_context(item);
    uint8_t index = variable_item_get_current_value_index(item);
    app->min_signal_index = index;

    const HotColdSignalPreset* presets = wireless_type_has_dbm_rssi(app->wireless_type)
                                              ? hot_cold_min_signal_presets_dbm
                                              : hot_cold_min_signal_presets_score;
    variable_item_set_current_value_text(item, presets[index].label);
}

static void configure_sound_changed(VariableItem* item) {
    HotColdApp* app = variable_item_get_context(item);
    uint8_t index = variable_item_get_current_value_index(item);
    app->sound_enabled = (index == 1);
    variable_item_set_current_value_text(item, app->sound_enabled ? "On" : "Off");
}

static void configure_enter_callback(void* context, uint32_t index) {
    HotColdApp* app = context;
    if(index >= configure_row_map_count) return;

    switch(configure_row_map[index]) {
    case ConfigureRowCableDetails:
        text_box_set_text(app->cable_details_box, kCableFinderDetails);
        text_box_set_focus(app->cable_details_box, TextBoxFocusStart);
        showing_cable_details = true;
        view_dispatcher_switch_to_view(app->view_dispatcher, HotColdViewCableDetails);
        break;
    case ConfigureRowDevice:
        scene_manager_next_scene(app->scene_manager, HotColdSceneDeviceScan);
        break;
    case ConfigureRowGo:
        if(wireless_type_has_device_target(app->wireless_type) && !app->target_selected) {
            notification_message(app->notifications, &sequence_blink_red_100);
        } else {
            scene_manager_next_scene(app->scene_manager, HotColdSceneGo);
        }
        break;
    default:
        // Channel/Frequency/IrMode/MinSignal/Sound are edited in place
        // with left/right, nothing to do on Enter.
        break;
    }
}

void hot_cold_scene_configure_on_enter(void* context) {
    HotColdApp* app = context;
    VariableItemList* list = app->variable_item_list;
    variable_item_list_reset(list);
    configure_row_map_count = 0;

    VariableItem* item;
    showing_cable_details = false;

    if(app->wireless_type == WirelessTypeCableFinder) {
        item = variable_item_list_add(list, "Setup & Pinout Guide", 1, NULL, app);
        variable_item_set_current_value_text(item, "Read >");
        configure_row_map[configure_row_map_count++] = ConfigureRowCableDetails;
    }

    if(wireless_type_has_device_target(app->wireless_type)) {
        item = variable_item_list_add(list, "Device", 1, NULL, app);
        configure_update_device_text(app, item);
        configure_row_map[configure_row_map_count++] = ConfigureRowDevice;
    }

    if(wireless_type_has_channel(app->wireless_type)) {
        bool is_bt = app->wireless_type == WirelessTypeBluetooth;
        uint8_t count = is_bt ? (uint8_t)(sizeof(bt_channels) / sizeof(bt_channels[0]) + 1) : 15;
        item = variable_item_list_add(list, "Channel", count, configure_channel_changed, app);

        uint8_t index = 0;
        if(app->channel > 0) {
            if(is_bt) {
                for(size_t i = 0; i < sizeof(bt_channels) / sizeof(bt_channels[0]); i++) {
                    if(bt_channels[i] == app->channel) index = (uint8_t)(i + 1);
                }
            } else {
                index = (uint8_t)app->channel;
            }
        }
        variable_item_set_current_value_index(item, index);
        configure_channel_changed(item);
        configure_row_map[configure_row_map_count++] = ConfigureRowChannel;
    }

    if(wireless_type_has_frequency(app->wireless_type)) {
        uint8_t count = (uint8_t)(subghz_scan_preset_frequency_count + 1);
        item = variable_item_list_add(
            list, "Frequency (MHz)", count, configure_frequency_changed, app);
        uint8_t index = 0;
        if(app->frequency != 0) {
            for(size_t i = 0; i < subghz_scan_preset_frequency_count; i++) {
                if(subghz_scan_preset_frequencies[i] == app->frequency) index = (uint8_t)(i + 1);
            }
        }
        variable_item_set_current_value_index(item, index);
        configure_frequency_changed(item);
        configure_row_map[configure_row_map_count++] = ConfigureRowFrequency;
    }

    if(wireless_type_has_ir_mode(app->wireless_type)) {
        item = variable_item_list_add(list, "IR Mode", 2, configure_ir_mode_changed, app);
        variable_item_set_current_value_index(item, app->ir_mode == IrModeData ? 0 : 1);
        configure_ir_mode_changed(item);
        configure_row_map[configure_row_map_count++] = ConfigureRowIrMode;
    }

    if(wireless_type_has_nfc_mode(app->wireless_type)) {
        item = variable_item_list_add(list, "NFC Mode", 2, configure_nfc_mode_changed, app);
        variable_item_set_current_value_index(item, app->nfc_mode == NfcScanModeCard ? 0 : 1);
        configure_nfc_mode_changed(item);
        configure_row_map[configure_row_map_count++] = ConfigureRowNfcMode;
    }

    // Minimum signal - always shown, unit depends on type.
    {
        size_t preset_count = wireless_type_has_dbm_rssi(app->wireless_type)
                                   ? HOT_COLD_MIN_SIGNAL_PRESETS_DBM_COUNT
                                   : HOT_COLD_MIN_SIGNAL_PRESETS_SCORE_COUNT;
        item = variable_item_list_add(
            list, "Min Signal", (uint8_t)preset_count, configure_min_signal_changed, app);
        if(app->min_signal_index >= preset_count) app->min_signal_index = 0;
        variable_item_set_current_value_index(item, (uint8_t)app->min_signal_index);
        configure_min_signal_changed(item);
        configure_row_map[configure_row_map_count++] = ConfigureRowMinSignal;
    }

    // Sound - always shown. The GO screen only actually beeps once you're
    // really close, even when this is on - see hot_cold_scene_go.c.
    {
        item = variable_item_list_add(list, "Sound", 2, configure_sound_changed, app);
        variable_item_set_current_value_index(item, app->sound_enabled ? 1 : 0);
        configure_sound_changed(item);
        configure_row_map[configure_row_map_count++] = ConfigureRowSound;
    }

    // GO - always last.
    item = variable_item_list_add(list, "-- GO --", 1, NULL, app);
    variable_item_set_current_value_text(item, "");
    configure_row_map[configure_row_map_count++] = ConfigureRowGo;

    variable_item_list_set_enter_callback(list, configure_enter_callback, app);
    variable_item_list_set_selected_item(list, 0);

    view_dispatcher_switch_to_view(app->view_dispatcher, HotColdViewVariableItemList);
}

bool hot_cold_scene_configure_on_event(void* context, SceneManagerEvent event) {
    HotColdApp* app = context;
    if(event.type == SceneManagerEventTypeBack && showing_cable_details) {
        showing_cable_details = false;
        view_dispatcher_switch_to_view(app->view_dispatcher, HotColdViewVariableItemList);
        return true;
    }
    return false;
}

void hot_cold_scene_configure_on_exit(void* context) {
    HotColdApp* app = context;
    variable_item_list_reset(app->variable_item_list);
}
