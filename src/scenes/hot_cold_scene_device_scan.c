#include "../hot_cold_i.h"
#include <stdio.h>
#include <string.h>

// Live WiFi device picker, driven by the ESP32 Marauder board's own
// `scanall`/`list -a`. We accumulate results into app->devices and
// periodically refresh the on-screen submenu. This scene is WiFi-only -
// Bluetooth's native RSSI meter (helpers/ble_scan.h) can't identify
// individual devices, so it has no picker (see wireless_type_has_device_target).

// Polling much faster than this floods Marauder's serial command parser
// (RSSI stops updating, worst case the link wedges).
#define DEVICE_SCAN_REFRESH_PERIOD_MS 2000

static FuriMutex* device_scan_mutex = NULL;
static FuriTimer* device_scan_timer = NULL;

static void format_display_name(HotColdDeviceEntry* entry) {
    if(entry->name[0] != '\0') {
        strlcpy(entry->display_name, entry->name, sizeof(entry->display_name));
    } else {
        // Hidden SSID - Marauder's `list -a` never gives us a BSSID to
        // fall back on for a vendor lookup.
        strlcpy(entry->display_name, "(hidden network)", sizeof(entry->display_name));
    }
}

static void device_scan_esp32_cb(const Esp32Device* device, void* context) {
    HotColdApp* app = context;

    furi_mutex_acquire(device_scan_mutex, FuriWaitForever);

    HotColdDeviceEntry* entry = NULL;
    for(size_t i = 0; i < app->device_count; i++) {
        if(strcmp(app->devices[i].selector, device->selector) == 0) {
            entry = &app->devices[i];
            break;
        }
    }
    if(!entry && app->device_count < HOT_COLD_MAX_DEVICES) {
        entry = &app->devices[app->device_count++];
        memset(entry, 0, sizeof(*entry));
        strlcpy(entry->selector, device->selector, sizeof(entry->selector));
        strlcpy(entry->name, device->name, sizeof(entry->name));
        format_display_name(entry);
    }
    if(entry) entry->rssi = device->rssi;

    furi_mutex_release(device_scan_mutex);

    view_dispatcher_send_custom_event(app->view_dispatcher, HotColdCustomEventDeviceListUpdated);
}

static void device_scan_timer_cb(void* context) {
    HotColdApp* app = context;
    esp32_uart_wifi_discovery_poll(app->esp32);
    view_dispatcher_send_custom_event(app->view_dispatcher, HotColdCustomEventDeviceListUpdated);
}

// Device rows are indices 0.. into app->devices; offset them well clear of
// the HotColdCustomEvent enum values so the two never collide.
#define DEVICE_SELECTED_EVENT_BASE 1000u

static void device_scan_submenu_cb(void* context, uint32_t index) {
    HotColdApp* app = context;
    view_dispatcher_send_custom_event(
        app->view_dispatcher, DEVICE_SELECTED_EVENT_BASE + index);
}

static void device_scan_rebuild(HotColdApp* app) {
    uint32_t prev_index = submenu_get_selected_item(app->submenu);
    submenu_reset(app->submenu);

    furi_mutex_acquire(device_scan_mutex, FuriWaitForever);
    if(app->device_count == 0) {
        submenu_set_header(app->submenu, "Scanning...");
    } else {
        char header[40];
        snprintf(header, sizeof(header), "Found %u - pick one", (unsigned)app->device_count);
        submenu_set_header(app->submenu, header);
    }
    for(size_t i = 0; i < app->device_count; i++) {
        char label[64];
        snprintf(
            label, sizeof(label), "%s (%ddBm)", app->devices[i].display_name, app->devices[i].rssi);
        submenu_add_item(app->submenu, label, i, device_scan_submenu_cb, app);
    }
    furi_mutex_release(device_scan_mutex);

    if(prev_index < app->device_count) submenu_set_selected_item(app->submenu, prev_index);
}

void hot_cold_scene_device_scan_on_enter(void* context) {
    HotColdApp* app = context;

    device_scan_mutex = furi_mutex_alloc(FuriMutexTypeNormal);
    app->device_count = 0;

    submenu_reset(app->submenu);
    submenu_set_header(app->submenu, "Scanning...");
    view_dispatcher_switch_to_view(app->view_dispatcher, HotColdViewSubmenu);

    esp32_uart_set_device_callback(app->esp32, device_scan_esp32_cb, app);
    esp32_uart_wifi_discovery_start(app->esp32, app->channel);

    device_scan_timer = furi_timer_alloc(device_scan_timer_cb, FuriTimerTypePeriodic, app);
    furi_timer_start(device_scan_timer, furi_ms_to_ticks(DEVICE_SCAN_REFRESH_PERIOD_MS));
}

bool hot_cold_scene_device_scan_on_event(void* context, SceneManagerEvent event) {
    HotColdApp* app = context;
    if(event.type != SceneManagerEventTypeCustom) return false;

    uint32_t custom = event.event;
    if(custom >= DEVICE_SELECTED_EVENT_BASE) {
        size_t index = custom - DEVICE_SELECTED_EVENT_BASE;
        furi_mutex_acquire(device_scan_mutex, FuriWaitForever);
        if(index < app->device_count) {
            HotColdDeviceEntry* entry = &app->devices[index];
            strlcpy(app->target_selector, entry->selector, sizeof(app->target_selector));
            strlcpy(app->target_name, entry->name, sizeof(app->target_name));
            app->target_selected = true;
        }
        furi_mutex_release(device_scan_mutex);

        scene_manager_previous_scene(app->scene_manager);
        return true;
    }

    if(custom == HotColdCustomEventDeviceListUpdated) {
        device_scan_rebuild(app);
        return true;
    }

    return false;
}

void hot_cold_scene_device_scan_on_exit(void* context) {
    HotColdApp* app = context;

    furi_timer_stop(device_scan_timer);
    furi_timer_free(device_scan_timer);
    device_scan_timer = NULL;

    esp32_uart_stop(app->esp32);
    esp32_uart_set_device_callback(app->esp32, NULL, NULL);

    furi_mutex_free(device_scan_mutex);
    device_scan_mutex = NULL;

    submenu_reset(app->submenu);
}
