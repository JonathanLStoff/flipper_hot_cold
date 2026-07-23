#include "../hot_cold_i.h"
#include <stdio.h>
#include <string.h>

// Live device picker, driven by the ESP32 Marauder board. WiFi only -
// Bluetooth has no device picker at all, see helpers/ble_scan.c.
//
// Polls `list -a` (access points) + `list -c` (clients/stations) every
// cycle, so the list shows both kinds mixed together, per the app spec
// ("find both wifi clients and wifi senders"). Clients are shown for
// visibility only: Marauder's `list -c` never prints an RSSI for a
// station (see the big comment in helpers/esp32_uart.h) - there's no live
// signal strength to track for one. Selecting a client instead tracks its
// *parent AP* as a proxy (same channel, same `foxhunt -w`), which only
// works if that AP has also been seen via `list -a` in this same
// discovery session - see device_scan_resolve_ap().

// Polling much faster than this floods Marauder's serial command parser
// (RSSI stops updating, worst case the link wedges).
#define DEVICE_SCAN_REFRESH_PERIOD_MS 2000

static FuriMutex* device_scan_mutex = NULL;
static FuriTimer* device_scan_timer = NULL;

static void format_display_name(HotColdApp* app, HotColdDeviceEntry* entry) {
    if(entry->is_client) {
        // Vendor-translate the client's own MAC (the only place we have a
        // real MAC to look up - AP rows never get a BSSID from Marauder,
        // see the big comment in helpers/esp32_uart.h). Known vendor:
        // "<Vendor> <MAC>". Unknown: "<MAC> Unknown" - reversed, so the
        // MAC (the only thing we're sure of) always reads first. Then the
        // parent AP's SSID, for "which network is this on" context.
        char vendor[48];
        char mac_mac[80];
        if(mac_vendor_lookup(app->mac_vendor_db, entry->mac, vendor, sizeof(vendor))) {
            snprintf(mac_mac, sizeof(mac_mac), "%s %s", vendor, entry->mac);
        } else {
            snprintf(mac_mac, sizeof(mac_mac), "%s Unknown", entry->mac);
        }

        if(entry->name[0] != '\0') {
            // entry->name holds the parent AP's SSID for a client row.
            // Copy out of `entry` first - passing entry->name directly as
            // a snprintf argument while writing into its sibling field
            // entry->display_name trips GCC's -Wrestrict on some SDK
            // toolchains.
            char name_copy[33];
            strlcpy(name_copy, entry->name, sizeof(name_copy));
            snprintf(
                entry->display_name, sizeof(entry->display_name), "%s -> %s", mac_mac, name_copy);
        } else {
            strlcpy(entry->display_name, mac_mac, sizeof(entry->display_name));
        }
        return;
    }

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
        if(app->devices[i].is_client != device->is_client) continue;
        if(device->is_client) {
            if(strcmp(app->devices[i].mac, device->mac) == 0) {
                entry = &app->devices[i];
                break;
            }
        } else {
            if(strcmp(app->devices[i].selector, device->selector) == 0) {
                entry = &app->devices[i];
                break;
            }
        }
    }
    if(!entry && app->device_count < HOT_COLD_MAX_DEVICES) {
        entry = &app->devices[app->device_count++];
        memset(entry, 0, sizeof(*entry));
        entry->is_client = device->is_client;
        strlcpy(entry->selector, device->selector, sizeof(entry->selector));
        strlcpy(entry->mac, device->mac, sizeof(entry->mac));
        strlcpy(entry->name, device->name, sizeof(entry->name));
        entry->channel = device->channel;
        format_display_name(app, entry);
        applog(
            "device_scan: new is_client=%d selector=%s mac=%s name=%s ch=%u",
            device->is_client,
            device->selector,
            device->mac,
            device->name,
            device->channel);
    }
    if(entry) entry->rssi = device->rssi;

    furi_mutex_release(device_scan_mutex);

    // Don't rebuild the submenu here - this callback fires once per
    // parsed line (dozens of times per `list -a`/`list -c` dump), and
    // submenu_reset() snaps the scroll position back to the top every
    // time it runs, which made it impossible to actually look at anything
    // past the first couple of rows before it jumped back. Just update
    // app->devices[] above and let device_scan_timer_cb's slower,
    // once-per-cycle event do the rebuild instead.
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
        char label[200];
        if(app->devices[i].is_client) {
            snprintf(label, sizeof(label), "[STA] %s", app->devices[i].display_name);
        } else {
            snprintf(
                label,
                sizeof(label),
                "[AP] %s (%ddBm)",
                app->devices[i].display_name,
                app->devices[i].rssi);
        }
        submenu_add_item(app->submenu, label, i, device_scan_submenu_cb, app);
    }
    furi_mutex_release(device_scan_mutex);

    if(prev_index < app->device_count) submenu_set_selected_item(app->submenu, prev_index);
}

// A client's parent AP has to have been seen via `list -a` in this same
// session to resolve a selector/channel for it - `list -c` alone never
// gives us either. Matches by SSID, which is all `list -c`'s header line
// gives us to go on.
static const HotColdDeviceEntry* device_scan_resolve_parent_ap(HotColdApp* app, const HotColdDeviceEntry* client) {
    for(size_t i = 0; i < app->device_count; i++) {
        if(!app->devices[i].is_client && strcmp(app->devices[i].name, client->name) == 0) {
            return &app->devices[i];
        }
    }
    return NULL;
}

void hot_cold_scene_device_scan_on_enter(void* context) {
    HotColdApp* app = context;

    device_scan_mutex = furi_mutex_alloc(FuriMutexTypeNormal);
    app->device_count = 0;

    submenu_reset(app->submenu);
    submenu_set_header(app->submenu, "Scanning...");
    view_dispatcher_switch_to_view(app->view_dispatcher, HotColdViewSubmenu);

    applog("device_scan: starting, channel_hint=%d", app->channel);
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

        bool resolved = false;
        if(index < app->device_count) {
            HotColdDeviceEntry* entry = &app->devices[index];

            if(!entry->is_client) {
                strlcpy(app->target_selector, entry->selector, sizeof(app->target_selector));
                strlcpy(app->target_name, entry->name, sizeof(app->target_name));
                app->target_mac[0] = '\0';
                app->target_channel = entry->channel;
                app->target_is_client = false;
                resolved = true;
                applog(
                    "device_scan: selected AP selector=%s name=%s ch=%u",
                    entry->selector,
                    entry->name,
                    entry->channel);
            } else {
                const HotColdDeviceEntry* ap = device_scan_resolve_parent_ap(app, entry);
                if(ap) {
                    strlcpy(app->target_selector, ap->selector, sizeof(app->target_selector));
                    strlcpy(app->target_name, ap->name, sizeof(app->target_name));
                    strlcpy(app->target_mac, entry->mac, sizeof(app->target_mac));
                    app->target_channel = ap->channel;
                    app->target_is_client = true;
                    resolved = true;
                    applog(
                        "device_scan: selected client mac=%s via parent AP selector=%s ch=%u",
                        entry->mac,
                        ap->selector,
                        ap->channel);
                } else {
                    applog(
                        "device_scan: selected client mac=%s but its parent AP %s hasn't been "
                        "seen via list -a yet - can't resolve a channel/selector for it",
                        entry->mac,
                        entry->name);
                }
            }
            if(resolved) app->target_selected = true;
        }
        furi_mutex_release(device_scan_mutex);

        if(!resolved) {
            notification_message(app->notifications, &sequence_blink_red_100);
            return true;
        }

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
