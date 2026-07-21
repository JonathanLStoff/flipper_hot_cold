#pragma once

#include <furi.h>
#include <gui/gui.h>
#include <gui/scene_manager.h>
#include <gui/view_dispatcher.h>
#include <gui/modules/submenu.h>
#include <gui/modules/variable_item_list.h>
#include <notification/notification.h>
#include <notification/notification_messages.h>

#include "helpers/wireless_type.h"
#include "helpers/esp32_uart.h"
#include "helpers/signal_source.h"
#include "scenes/hot_cold_scene.h"
#include "views/go_view.h"

#define HOT_COLD_MAX_DEVICES 40

// WiFi only - Bluetooth's native RSSI meter can't identify individual
// devices, so there's no picker for it (see wireless_type_has_device_target).
typedef struct {
    char selector[8]; // Marauder's `list -a` index, as text - pass straight to `foxhunt -w`
    char name[33]; // SSID, may be empty for a hidden network
    char display_name[40]; // what's shown in the picker: name, or "(hidden network)"
    int8_t rssi;
} HotColdDeviceEntry;

typedef enum {
    HotColdViewSubmenu,
    HotColdViewVariableItemList,
    HotColdViewGo,
} HotColdViewId;

// "Minimum signal" presets. WiFi/Bluetooth/SubGHz use real dBm; Infrared/
// RFID/NFC use the synthetic 0-100 closeness score from signal_source.h -
// same struct, different unit, selected by wireless_type_has_dbm_rssi().
typedef struct {
    const char* label;
    int32_t threshold;
} HotColdSignalPreset;

static const HotColdSignalPreset hot_cold_min_signal_presets_dbm[] = {
    {"Any signal", -120},
    {"Very far (-100dBm)", -100},
    {"Far (-85dBm)", -85},
    {"Medium (-70dBm)", -70},
    {"Close (-55dBm)", -55},
    {"Very close (-40dBm)", -40},
};
#define HOT_COLD_MIN_SIGNAL_PRESETS_DBM_COUNT \
    (sizeof(hot_cold_min_signal_presets_dbm) / sizeof(hot_cold_min_signal_presets_dbm[0]))

static const HotColdSignalPreset hot_cold_min_signal_presets_score[] = {
    {"Any activity", 0},
    {"Low (25%)", 25},
    {"Medium (50%)", 50},
    {"High (75%)", 75},
};
#define HOT_COLD_MIN_SIGNAL_PRESETS_SCORE_COUNT \
    (sizeof(hot_cold_min_signal_presets_score) / sizeof(hot_cold_min_signal_presets_score[0]))

typedef struct HotColdApp {
    Gui* gui;
    SceneManager* scene_manager;
    ViewDispatcher* view_dispatcher;

    Submenu* submenu;
    VariableItemList* variable_item_list;
    GoView* go_view;

    NotificationApp* notifications;

    Esp32Uart* esp32;
    SignalSource* signal_source;

    // ---------- configuration, set across the TypeSelect/Configure/DeviceScan scenes ----------
    WirelessType wireless_type;

    char target_selector[8]; // WiFi only: Marauder `list -a` index
    char target_name[33]; // WiFi only: SSID
    bool target_selected;

    // WiFi: best-effort hint (see helpers/esp32_uart.h). Bluetooth: a real,
    // hard channel restriction (see helpers/ble_scan.h). <= 0 means "All".
    int channel;
    uint32_t frequency; // SubGHz, Hz. 0 means "All".
    IrMode ir_mode;

    size_t min_signal_index;
    bool sound_enabled; // GO screen only beeps when this is on AND you're really close

    // ---------- device scan scene state ----------
    HotColdDeviceEntry devices[HOT_COLD_MAX_DEVICES];
    size_t device_count;
} HotColdApp;

int32_t hot_cold_app(void* p);
