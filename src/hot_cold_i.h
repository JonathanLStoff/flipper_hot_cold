#pragma once

#include <furi.h>
#include <gui/gui.h>
#include <gui/scene_manager.h>
#include <gui/view_dispatcher.h>
#include <gui/modules/submenu.h>
#include <gui/modules/variable_item_list.h>
#include <gui/modules/text_box.h>
#include <notification/notification.h>
#include <notification/notification_messages.h>
#include <storage/storage.h>

#include "helpers/wireless_type.h"
#include "helpers/esp32_uart.h"
#include "helpers/signal_source.h"
#include "helpers/applog.h"
#include "helpers/mac_vendor.h"
#include "helpers/nfc_scan.h"
#include "scenes/hot_cold_scene.h"
#include "views/go_view.h"

#define HOT_COLD_MAX_DEVICES 40

// Populated by the DeviceScan scene - WiFi only, Bluetooth has no device
// picker (its raw-RX reading can't identify a specific device, only "how
// much energy is on this channel" - see helpers/ble_scan.c):
//
//   AP (is_client == false): `selector` is Marauder's `list -a` index, as
//     text - pass straight to `foxhunt -w`. `name` is the SSID, may be
//     empty for a hidden network.
//   Client (is_client == true): `mac` is the station's real MAC
//     (Marauder's `list -c` exposes this, unlike `list -a`'s APs). `name`
//     holds its parent AP's SSID instead, for display/channel lookup.
typedef struct {
    bool is_client;
    char selector[8]; // AP only
    char name[33];
    char mac[18];
    uint8_t channel; // resolved channel to lock onto when tracking this entry
    char display_name[160]; // what's shown in the picker
    int8_t rssi;
} HotColdDeviceEntry;

typedef enum {
    HotColdViewSubmenu,
    HotColdViewVariableItemList,
    HotColdViewGo,
    HotColdViewCableDetails,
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
    TextBox* cable_details_box;

    Storage* storage;
    NotificationApp* notifications;

    Esp32Uart* esp32;
    SignalSource* signal_source;
    MacVendorDb* mac_vendor_db;

    // ---------- configuration, set across the TypeSelect/Configure/DeviceScan scenes ----------
    WirelessType wireless_type;

    bool target_is_client; // WiFi only: selected entry was a client, not an AP
    char target_selector[8]; // WiFi AP only: Marauder `list -a` index
    char target_mac[18]; // WiFi client's real MAC (display only)
    char target_name[33]; // WiFi SSID (AP's own, or a client's parent AP)
    uint8_t target_channel; // WiFi only: resolved channel to lock onto for tracking
    bool target_selected;

    // WiFi: best-effort discovery hint (see helpers/esp32_uart.h) -
    // tracking always uses target_channel instead, which is a hard lock.
    // <= 0 means "All". Bluetooth: which of the 3 BLE advertising
    // channels (37/38/39) to listen on - a real, hard restriction here,
    // since the Flipper's own radio can only listen on one at a time (see
    // helpers/ble_scan.c). <= 0 means hop all three.
    int channel;
    uint32_t frequency; // SubGHz, Hz. 0 means "All".
    IrMode ir_mode;
    NfcScanMode nfc_mode;

    size_t min_signal_index;
    bool sound_enabled; // GO screen only beeps when this is on AND you're really close

    // ---------- device scan scene state ----------
    HotColdDeviceEntry devices[HOT_COLD_MAX_DEVICES];
    size_t device_count;
} HotColdApp;

int32_t hot_cold_app(void* p);
