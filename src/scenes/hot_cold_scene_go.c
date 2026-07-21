#include "../hot_cold_i.h"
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
        if(app->channel > 0) {
            snprintf(model.config_summary, sizeof(model.config_summary), "Ch %d", app->channel);
        } else {
            snprintf(model.config_summary, sizeof(model.config_summary), "All ch");
        }
    } else if(app->wireless_type == WirelessTypeSubGhz) {
        snprintf(model.config_summary, sizeof(model.config_summary), "%s", reading.label);
    } else if(app->wireless_type == WirelessTypeInfrared) {
        snprintf(
            model.config_summary,
            sizeof(model.config_summary),
            "%s",
            app->ir_mode == IrModeData ? "Data" : "All");
    }
    strlcpy(model.target_line, reading.label, sizeof(model.target_line));

    go_view_set_model(app->go_view, &model);
    go_apply_feedback(app, percent, reading.valid);

    return true;
}

void hot_cold_scene_go_on_enter(void* context) {
    HotColdApp* app = context;

    go_led_tick_counter = 0;
    go_speaker_acquired = furi_hal_speaker_acquire(1000);

    bool link_ok = true;
    if(wireless_type_needs_esp32(app->wireless_type)) {
        link_ok = esp32_uart_ping(app->esp32, 500);
    }

    if(!link_ok) {
        GoViewModel model = {0};
        model.link_ok = false;
        strlcpy(model.type_name, wireless_type_names_short[app->wireless_type], sizeof(model.type_name));
        go_view_set_model(app->go_view, &model);
    } else {
        memset(&go_config, 0, sizeof(go_config));
        go_config.type = app->wireless_type;
        strlcpy(go_config.target_selector, app->target_selector, sizeof(go_config.target_selector));
        strlcpy(go_config.target_name, app->target_name, sizeof(go_config.target_name));
        go_config.channel = app->channel;
        go_config.frequency = app->frequency;
        go_config.ir_mode = app->ir_mode;
        signal_source_start(app->signal_source, &go_config);
        go_stuck_since_tick = furi_get_tick();
    }

    view_dispatcher_switch_to_view(app->view_dispatcher, HotColdViewGo);

    go_timer = furi_timer_alloc(go_timer_cb, FuriTimerTypePeriodic, app);
    furi_timer_start(go_timer, furi_ms_to_ticks(GO_TICK_PERIOD_MS));
}

void hot_cold_scene_go_on_exit(void* context) {
    HotColdApp* app = context;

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
