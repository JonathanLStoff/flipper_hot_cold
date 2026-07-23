#include "../hot_cold_i.h"
#include "../helpers/ble_scan.h"
#include <stdio.h>
#include <string.h>

// The live hot/cold screen: polls the active SignalSource on a 100ms timer,
// turns the reading into a 0-100 "closeness" percent, and drives the big
// number view plus LED color tier and an optional proportional beep so you
// can track without staring at the screen.

#define GO_TICK_PERIOD_MS 100
#define GO_DBM_FAR -100
#define GO_DBM_CLOSE -30
#define GO_SOUND_CLOSE_THRESHOLD 85 // only beep once you're "ON TOP OF IT!"
#define GO_STUCK_RETRY_MS 5000 // re-issue WiFi tracking if we never get a reading

static FuriTimer* go_timer = NULL;
static bool go_speaker_acquired = false;
static uint32_t go_led_tick_counter = 0;
static SignalSourceConfig go_config;
static uint32_t go_stuck_since_tick;
static bool go_link_ok = true;

static int32_t go_percent_from_reading(const SignalReading* reading) {
    if(!reading->valid) return 0;
    if(!reading->is_dbm) {
        int32_t v = reading->value;
        if(v < 0) v = 0;
        if(v > 100) v = 100;
        return v;
    }
    int32_t v = reading->value;
    if(v < GO_DBM_FAR) v = GO_DBM_FAR;
    if(v > GO_DBM_CLOSE) v = GO_DBM_CLOSE;
    return (v - GO_DBM_FAR) * 100 / (GO_DBM_CLOSE - GO_DBM_FAR);
}

static void go_apply_feedback(HotColdApp* app, int32_t percent, bool valid) {
    // LED tier, throttled so it doesn't fight its own blink sequences.
    go_led_tick_counter++;
    if(valid && (go_led_tick_counter % 5) == 0) {
        if(percent >= 65) {
            notification_message(app->notifications, &sequence_blink_green_100);
        } else if(percent >= 30) {
            notification_message(app->notifications, &sequence_blink_yellow_100);
        } else {
            notification_message(app->notifications, &sequence_blink_red_100);
        }
    }

    // Only beep once you're REALLY close, and only if the user left sound on.
    if(go_speaker_acquired) {
        if(app->sound_enabled && valid && percent >= GO_SOUND_CLOSE_THRESHOLD) {
            float freq = 200.0f + ((float)percent * 18.0f);
            furi_hal_speaker_start(freq, 0.6f);
        } else {
            furi_hal_speaker_stop();
        }
    }
}

static void go_timer_cb(void* context) {
    HotColdApp* app = context;
    view_dispatcher_send_custom_event(app->view_dispatcher, HotColdCustomEventGoTick);
}

bool hot_cold_scene_go_on_event(void* context, SceneManagerEvent event) {
    HotColdApp* app = context;
    if(event.type != SceneManagerEventTypeCustom) return false;
    if(event.event != HotColdCustomEventGoTick) return false;
    // The GO view model was already set to the link-error screen once in
    // on_enter - don't poll a signal source that was never started (it'd
    // just read back whatever the *previous* session's config left behind,
    // e.g. Bluetooth silently showing a stale WiFi reading) and don't
    // overwrite that error screen every tick.
    if(!go_link_ok) return true;

    SignalReading reading = signal_source_poll(app->signal_source);
    int32_t percent = go_percent_from_reading(&reading);

    // WiFi tracking sometimes never gets its first reading (e.g. the
    // ESP32's serial link hiccups right as `foxhunt -w` goes out) and
    // otherwise just sits there forever - periodically re-issue tracking
    // until a reading comes through.
    if(app->wireless_type == WirelessTypeWifi) {
        uint32_t now = furi_get_tick();
        if(reading.valid) {
            go_stuck_since_tick = now;
        } else {
            uint32_t elapsed_ms = (now - go_stuck_since_tick) * 1000 / furi_kernel_get_tick_frequency();
            if(elapsed_ms >= GO_STUCK_RETRY_MS) {
                applog("go: stuck for %lums with no reading, re-issuing tracking", (unsigned long)elapsed_ms);
                signal_source_stop(app->signal_source);
                signal_source_start(app->signal_source, &go_config);
                go_stuck_since_tick = now;
            }
        }
    }

    const HotColdSignalPreset* presets = wireless_type_has_dbm_rssi(app->wireless_type)
                                              ? hot_cold_min_signal_presets_dbm
                                              : hot_cold_min_signal_presets_score;
    int32_t threshold = presets[app->min_signal_index].threshold;
    bool below_threshold = reading.valid && reading.value < threshold;

    GoViewModel model = {0};
    model.valid = reading.valid;
    model.is_dbm = reading.is_dbm;
    model.value = reading.value;
    model.percent = percent;
    model.below_threshold = below_threshold;
    model.link_ok = true;
    strlcpy(model.type_name, wireless_type_names_short[app->wireless_type], sizeof(model.type_name));

    if(app->wireless_type == WirelessTypeWifi) {
        // What's actually being tracked, not the channel - a client is
        // tracked by its own MAC (via its parent AP as a proxy - see
        // esp32_uart_wifi_track_ap_start()), an AP by its SSID.
        if(app->target_is_client) {
            snprintf(model.config_summary, sizeof(model.config_summary), "%s", app->target_mac);
        } else {
            snprintf(
                model.config_summary,
                sizeof(model.config_summary),
                "%s",
                app->target_name[0] != '\0' ? app->target_name : "(hidden network)");
        }
        // The AP's actual (locked) channel, not the discovery hint - see
        // esp32_uart_wifi_track_ap_start(). Tucked into the corner instead
        // of the header now that the header shows the tracked device.
        if(app->target_channel > 0) {
            snprintf(model.corner_text, sizeof(model.corner_text), "Ch %u", app->target_channel);
        } else {
            snprintf(model.corner_text, sizeof(model.corner_text), "Ch ?");
        }
    } else if(app->wireless_type == WirelessTypeBluetooth) {
        if(app->channel > 0) {
            snprintf(model.config_summary, sizeof(model.config_summary), "Ch %d", app->channel);
        } else {
            snprintf(model.config_summary, sizeof(model.config_summary), "Hop 37/38/39");
        }
    } else if(app->wireless_type == WirelessTypeSubGhz) {
        snprintf(model.config_summary, sizeof(model.config_summary), "%s", reading.label);
    } else if(app->wireless_type == WirelessTypeInfrared) {
        snprintf(
            model.config_summary,
            sizeof(model.config_summary),
            "%s",
            app->ir_mode == IrModeData ? "Data" : "All");
    } else if(app->wireless_type == WirelessTypeNfc) {
        snprintf(
            model.config_summary,
            sizeof(model.config_summary),
            "%s",
            app->nfc_mode == NfcScanModeReader ? "Reader" : "Card");
    }

    go_view_set_model(app->go_view, &model);
    go_apply_feedback(app, percent, reading.valid);

    return true;
}

void hot_cold_scene_go_on_enter(void* context) {
    HotColdApp* app = context;

    applog(
        "go_on_enter: type=%d target_selector=%s target_name=%s target_channel=%u "
        "target_is_client=%d",
        app->wireless_type,
        app->target_selector,
        app->target_name,
        app->target_channel,
        app->target_is_client);

    go_led_tick_counter = 0;
    go_speaker_acquired = furi_hal_speaker_acquire(1000);

    bool link_ok = true;
    const char* link_error_title = "";
    const char* link_error_detail = "";
    if(wireless_type_needs_esp32(app->wireless_type)) {
        link_ok = esp32_uart_ping(app->esp32, 500);
        applog("go_on_enter: esp32_uart_ping -> %d", link_ok);
    } else if(app->wireless_type == WirelessTypeBluetooth && !ble_scan_is_supported()) {
        link_ok = false;
        link_error_title = "BLE scan unsupported";
        link_error_detail = "Needs Full BLE radio stack";
        applog("go_on_enter: ble_scan_is_supported -> false");
    }

    go_link_ok = link_ok;

    if(!link_ok) {
        GoViewModel model = {0};
        model.link_ok = false;
        strlcpy(model.link_error_title, link_error_title, sizeof(model.link_error_title));
        strlcpy(model.link_error_detail, link_error_detail, sizeof(model.link_error_detail));
        strlcpy(model.type_name, wireless_type_names_short[app->wireless_type], sizeof(model.type_name));
        go_view_set_model(app->go_view, &model);
    } else {
        memset(&go_config, 0, sizeof(go_config));
        go_config.type = app->wireless_type;
        strlcpy(go_config.target_selector, app->target_selector, sizeof(go_config.target_selector));
        strlcpy(go_config.target_name, app->target_name, sizeof(go_config.target_name));
        // WiFi tracking always uses the resolved AP channel (a hard lock -
        // see esp32_uart_wifi_track_ap_start()), not the discovery hint.
        go_config.channel =
            (app->wireless_type == WirelessTypeWifi) ? (int)app->target_channel : app->channel;
        go_config.frequency = app->frequency;
        go_config.ir_mode = app->ir_mode;
        go_config.nfc_mode = app->nfc_mode;
        signal_source_start(app->signal_source, &go_config);
        go_stuck_since_tick = furi_get_tick();
    }

    view_dispatcher_switch_to_view(app->view_dispatcher, HotColdViewGo);

    go_timer = furi_timer_alloc(go_timer_cb, FuriTimerTypePeriodic, app);
    furi_timer_start(go_timer, furi_ms_to_ticks(GO_TICK_PERIOD_MS));
}

void hot_cold_scene_go_on_exit(void* context) {
    HotColdApp* app = context;

    applog("go_on_exit");
    furi_timer_stop(go_timer);
    furi_timer_free(go_timer);
    go_timer = NULL;

    signal_source_stop(app->signal_source);

    if(go_speaker_acquired) {
        furi_hal_speaker_stop();
        furi_hal_speaker_release();
        go_speaker_acquired = false;
    }
}
