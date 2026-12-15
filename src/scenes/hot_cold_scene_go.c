#include "../hot_cold_i.h"
#include "../helpers/ble_scan.h"
#include <furi_hal_adc.h>
#include <furi_hal_gpio.h>
#include <furi_hal_ibutton.h>
#include <furi_hal_resources.h>
#include <stdio.h>
#include <string.h>

// The live hot/cold screen: polls the active SignalSource on a 100ms timer,
// turns the reading into a 0-100 "closeness" percent, and drives the big
// number view plus LED color tier and an optional proportional beep so you
// can track without staring at the screen.

#define GO_TICK_PERIOD_MS 100
#define GO_SUBGHZ_TICK_PERIOD_MS 35
#define GO_CABLE_TICK_PERIOD_MS 30
#define GO_DBM_FAR -100
#define GO_DBM_CLOSE -30
#define GO_COAX_DBM_CEIL -35
#define GO_SOUND_CLOSE_THRESHOLD 85 // only beep once you're "ON TOP OF IT!"

static const uint32_t go_coax_freq_presets[] = {
    433920000,
    315000000,
    915000000,
};
#define GO_COAX_FREQ_COUNT (sizeof(go_coax_freq_presets) / sizeof(go_coax_freq_presets[0]))

static FuriTimer* go_timer = NULL;
static bool go_speaker_acquired = false;
static uint32_t go_led_tick_counter = 0;
static SignalSourceConfig go_config;
static bool go_link_ok = true;

// Sub-GHz coax tracer state
static bool go_ema_init = false;
static float go_ema_dbm = -100.0f;
static int32_t go_peak_dbm = -120;
static int32_t go_floor_dbm = -95;
static bool go_muted = false;
static size_t go_freq_idx = 0;
static int32_t go_pulse_min = 0;
static int32_t go_pulse_max = -127;
static uint32_t go_pulse_win_start = 0;
static bool go_pulse_detected = false;
static uint32_t go_last_beep_ms = 0;
static bool go_beep_active = false;
static uint32_t go_beep_end_ms = 0;
static bool go_touch_detected = false;
static uint32_t go_touch_hold_until = 0;
static FuriHalAdcHandle* go_adc = NULL;
static uint16_t go_a7_ring[16];
static uint8_t go_a7_idx = 0;
static uint8_t go_a7_filled = 0;

// 2-samples/bit template for ESP32 coded beacon ID 0xD2 (11010010, 60ms/bit, 30ms/sample)
static const int8_t kCoaxIdTmpl[16] = {
    1, 1, 1, 1, -1, -1, 1, 1, -1, -1, -1, -1, 1, 1, -1, -1,
};

// Sample A7 (Pin 2, PA7 = ADC Channel 12) average millivolts.
static uint16_t go_a7_read_avg_mv(void) {
    if(!go_adc) return 0;
    uint32_t sum = 0;
    for(int i = 0; i < 4; i++) {
        uint16_t raw = furi_hal_adc_read(go_adc, FuriHalAdcChannel12);
        sum += (uint32_t)furi_hal_adc_convert_to_voltage(go_adc, raw);
    }
    return (uint16_t)(sum / 4);
}

// Weak-signal matched-filter correlator for 0xD2 on A7 ADC.
// Returns true ONLY when swing >= 25 mV AND normalized correlation >= 62%.
static bool go_a7_correlate_id(uint32_t* out_swing, int32_t* out_corr) {
    if(go_a7_filled < 16) {
        if(out_swing) *out_swing = 0;
        if(out_corr) *out_corr = 0;
        return false;
    }
    uint32_t mn = 9999, mx = 0, sum = 0;
    for(int i = 0; i < 16; i++) {
        uint32_t v = go_a7_ring[i];
        if(v < mn) mn = v;
        if(v > mx) mx = v;
        sum += v;
    }
    uint32_t swing = (mx > mn) ? (mx - mn) : 0;
    if(out_swing) *out_swing = swing;
    if(swing < 25) {
        if(out_corr) *out_corr = 0;
        return false;
    }
    int32_t avg = (int32_t)(sum / 16);
    int32_t abs_sum = 0;
    int32_t centered[16];
    for(int i = 0; i < 16; i++) {
        int32_t c = (int32_t)go_a7_ring[i] - avg;
        centered[i] = c;
        abs_sum += (c >= 0) ? c : -c;
    }
    if(abs_sum < 16) {
        if(out_corr) *out_corr = 0;
        return false;
    }
    int32_t best_dot = 0;
    for(int shift = 0; shift < 16; shift++) {
        int32_t dot = 0;
        for(int i = 0; i < 16; i++) {
            dot += centered[(i + shift) & 15] * kCoaxIdTmpl[i];
        }
        if(dot > best_dot) best_dot = dot;
    }
    int32_t corr_pct = (best_dot * 100) / abs_sum;
    if(out_corr) *out_corr = corr_pct;
    return corr_pct >= 62;
}

static inline bool go_is_subghz_mode(WirelessType t) {
    return t == WirelessTypeSubGhz || t == WirelessTypeCableFinder;
}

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
    go_led_tick_counter++;

    // Cable Finder A7 touch: SOLID BLUE LED + 2800 Hz tone, overriding RF LED/beeps.
    if(app->wireless_type == WirelessTypeCableFinder && go_touch_detected) {
        notification_message(app->notifications, &sequence_set_only_blue_255);
        if(go_speaker_acquired && app->sound_enabled && !go_muted) {
            furi_hal_speaker_start(2800.0f, 0.85f);
            go_beep_active = true;
            go_beep_end_ms = furi_get_tick() + furi_ms_to_ticks(80);
        }
        return;
    }

    if(app->wireless_type == WirelessTypeCableFinder && !go_touch_detected) {
        notification_message(app->notifications, &sequence_reset_blue);
    }

    // LED tier, throttled so it doesn't fight its own blink sequences.
    if(valid && (go_led_tick_counter % 5) == 0) {
        if(percent >= 65) {
            notification_message(app->notifications, &sequence_blink_green_100);
        } else if(percent >= 30) {
            notification_message(app->notifications, &sequence_blink_yellow_100);
        } else {
            notification_message(app->notifications, &sequence_blink_red_100);
        }
    }

    // Sub-GHz / Cable Finder Geiger-counter beep (RF only)
    if(go_is_subghz_mode(app->wireless_type)) {
        if(go_speaker_acquired) {
            uint32_t now = furi_get_tick();
            if(go_beep_active && now >= go_beep_end_ms) {
                furi_hal_speaker_stop();
                go_beep_active = false;
            }
            if(app->sound_enabled && !go_muted && valid && percent > 0) {
                uint32_t interval_ms = (uint32_t)(600 - (percent * 545 / 100));
                if(interval_ms < 55) interval_ms = 55;
                if(!go_beep_active && (now - go_last_beep_ms) >= furi_ms_to_ticks(interval_ms)) {
                    float freq = 500.0f + ((float)percent * 11.0f);
                    furi_hal_speaker_start(freq, 0.7f);
                    go_beep_active = true;
                    go_last_beep_ms = now;
                    go_beep_end_ms = now + furi_ms_to_ticks(25);
                }
            } else if(go_beep_active) {
                furi_hal_speaker_stop();
                go_beep_active = false;
            }
        }
        return;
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

static bool go_subghz_input_cb(InputEvent* event, void* context) {
    HotColdApp* app = context;
    if(!app || !go_is_subghz_mode(app->wireless_type)) return false;

    if(event->key == InputKeyBack) {
        if(event->type == InputTypeShort) {
            go_muted = !go_muted;
            if(go_muted && go_speaker_acquired) {
                furi_hal_speaker_stop();
                go_beep_active = false;
            }
            return true;
        }
        if(event->type == InputTypeLong) {
            scene_manager_previous_scene(app->scene_manager);
            return true;
        }
        return true;
    }

    if(event->type != InputTypeShort && event->type != InputTypeRepeat && event->type != InputTypeLong) {
        return false;
    }

    if(event->key == InputKeyUp) {
        if(go_floor_dbm < -55) go_floor_dbm += 5;
        return true;
    } else if(event->key == InputKeyDown) {
        if(go_floor_dbm > -105) go_floor_dbm -= 5;
        return true;
    } else if(event->key == InputKeyOk) {
        if(event->type == InputTypeLong && go_ema_init) {
            go_floor_dbm = (int32_t)go_ema_dbm + 2;
            if(go_floor_dbm < -105) go_floor_dbm = -105;
            if(go_floor_dbm > -55) go_floor_dbm = -55;
        }
        go_peak_dbm = go_ema_init ? (int32_t)go_ema_dbm : -120;
        return true;
    } else if(
        app->wireless_type == WirelessTypeSubGhz &&
        (event->key == InputKeyLeft || event->key == InputKeyRight) &&
        event->type == InputTypeShort) {
        if(event->key == InputKeyRight) {
            go_freq_idx = (go_freq_idx + 1) % GO_COAX_FREQ_COUNT;
        } else {
            go_freq_idx = (go_freq_idx + GO_COAX_FREQ_COUNT - 1) % GO_COAX_FREQ_COUNT;
        }
        app->frequency = go_coax_freq_presets[go_freq_idx];
        go_config.frequency = app->frequency;
        signal_source_stop(app->signal_source);
        signal_source_start(app->signal_source, &go_config);
        go_ema_init = false;
        go_peak_dbm = -120;
        return true;
    }
    return false;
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

    if(go_is_subghz_mode(app->wireless_type) && reading.valid) {
        int32_t raw = reading.value;
        if(!go_ema_init) {
            go_ema_dbm = (float)raw;
            go_peak_dbm = raw;
            go_ema_init = true;
            go_pulse_min = raw;
            go_pulse_max = raw;
            go_pulse_win_start = furi_get_tick();
        } else {
            go_ema_dbm = go_ema_dbm * 0.65f + (float)raw * 0.35f;
        }
        if(raw > go_peak_dbm) go_peak_dbm = raw;

        if(raw < go_pulse_min) go_pulse_min = raw;
        if(raw > go_pulse_max) go_pulse_max = raw;
        uint32_t now = furi_get_tick();
        if((now - go_pulse_win_start) >= furi_ms_to_ticks(400)) {
            go_pulse_detected = ((go_pulse_max - go_pulse_min) >= 6);
            go_pulse_min = raw;
            go_pulse_max = raw;
            go_pulse_win_start = now;
        }

        reading.value = (int32_t)(go_ema_dbm + (go_ema_dbm >= 0 ? 0.5f : -0.5f));
        if((go_led_tick_counter % 10) == 0) {
            applog(
                "COAX_RSSI: raw=%ld ema=%ld pk=%ld pulse=%d",
                (long)raw,
                (long)reading.value,
                (long)go_peak_dbm,
                (int)go_pulse_detected);
        }
        int32_t v = reading.value;
        if(v <= go_floor_dbm) {
            percent = 0;
        } else if(v >= GO_COAX_DBM_CEIL) {
            percent = 100;
        } else {
            percent = (v - go_floor_dbm) * 100 / (GO_COAX_DBM_CEIL - go_floor_dbm);
        }
    }

    // WiFi tracking can quietly stop updating - `foxhunt -w` never taking
    // (the ESP32's serial link hiccups right as it goes out), or dying
    // mid-hunt. Re-issue it whenever the live stream goes silent.
    //
    // This used to key off `!reading.valid`, which meant it only ever
    // helped before the *first* reading: once `list -a` had handed back
    // its write-once RSSI the reading looked valid forever, so a dead
    // fox-hunt was never retried and the number on screen simply never
    // moved again. signal_source_wifi_stream_stalled() asks the question
    // that actually matters instead.
    if(signal_source_wifi_stream_stalled(app->signal_source)) {
        signal_source_wifi_retry_tracking(app->signal_source);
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
    } else if(go_is_subghz_mode(app->wireless_type)) {
        snprintf(model.config_summary, sizeof(model.config_summary), "%s", reading.label);
        model.show_coax_hud = true;
        model.peak_dbm = go_peak_dbm;
        model.floor_dbm = go_floor_dbm;
        model.pulse_detected = go_pulse_detected;
        model.muted = go_muted;
        if(app->wireless_type == WirelessTypeCableFinder) {
            // A7 (Pin 2, PA7 = ADC12) coded-ID (0xD2) matched-filter correlator —
            // Flipper GND on coax center pole, A7 on coax shield/ground.
            // Triggers ONLY on the exact ESP32 0xD2 coded pulse, robust down to
            // ~25 mV weak signal, immune to random metal, DC ground, or 60Hz hum.
            model.is_cable_finder = true;
            go_a7_ring[go_a7_idx] = go_a7_read_avg_mv();
            go_a7_idx = (uint8_t)((go_a7_idx + 1) & 15);
            if(go_a7_filled < 16) go_a7_filled++;
            uint32_t swing = 0;
            int32_t corr = 0;
            bool matched = go_a7_correlate_id(&swing, &corr);
            uint32_t now = furi_get_tick();
            if(matched) {
                // Reset 3-second hold timer on each decoded 0xD2 packet (never adds time)
                go_touch_hold_until = now + furi_ms_to_ticks(3000);
            }
            go_touch_detected =
                (go_touch_hold_until != 0) && ((int32_t)(go_touch_hold_until - now) > 0);
            if(!go_touch_detected) {
                go_touch_hold_until = 0;
            }
            if((go_led_tick_counter % 10) == 0) {
                applog(
                    "CABLE_A7_ID: swing=%lu corr=%ld%% match=%d hold=%d",
                    (unsigned long)swing,
                    (long)corr,
                    (int)matched,
                    (int)go_touch_detected);
            }
            model.touch_detected = go_touch_detected;
            if(go_touch_detected) {
                strlcpy(model.corner_text, "ID:OK", sizeof(model.corner_text));
            } else if(reading.valid && percent > 0) {
                strlcpy(model.corner_text, "RF", sizeof(model.corner_text));
            }
        }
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
            app->nfc_mode == NfcScanModeCard ? "Card" : "Reader");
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
    go_ema_init = false;
    go_peak_dbm = -120;
    go_floor_dbm = (app->wireless_type == WirelessTypeCableFinder) ? -75 : -95;
    go_muted = false;
    go_pulse_detected = false;
    go_touch_detected = false;
    go_touch_hold_until = 0;
    go_beep_active = false;
    go_last_beep_ms = 0;
    go_freq_idx = 0;
    if(app->wireless_type == WirelessTypeCableFinder) {
        app->frequency = 433920000;
        furi_hal_gpio_init(&gpio_ext_pa7, GpioModeAnalog, GpioPullNo, GpioSpeedLow);
        go_adc = furi_hal_adc_acquire();
        furi_hal_adc_configure(go_adc);
        memset(go_a7_ring, 0, sizeof(go_a7_ring));
        go_a7_idx = 0;
        go_a7_filled = 0;
    } else if(app->wireless_type == WirelessTypeSubGhz && app->frequency == 0) {
        app->frequency = 433920000;
    }
    for(size_t i = 0; i < GO_COAX_FREQ_COUNT; i++) {
        if(app->frequency == go_coax_freq_presets[i]) {
            go_freq_idx = i;
            break;
        }
    }
    go_speaker_acquired = furi_hal_speaker_acquire(1000);
    go_view_set_input_callback(app->go_view, go_subghz_input_cb, app);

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
    }

    view_dispatcher_switch_to_view(app->view_dispatcher, HotColdViewGo);

    go_timer = furi_timer_alloc(go_timer_cb, FuriTimerTypePeriodic, app);
    uint32_t period = GO_TICK_PERIOD_MS;
    if(app->wireless_type == WirelessTypeCableFinder) {
        period = GO_CABLE_TICK_PERIOD_MS;
    } else if(app->wireless_type == WirelessTypeSubGhz) {
        period = GO_SUBGHZ_TICK_PERIOD_MS;
    }
    furi_timer_start(go_timer, furi_ms_to_ticks(period));
}

void hot_cold_scene_go_on_exit(void* context) {
    HotColdApp* app = context;

    applog("go_on_exit");
    if(app->wireless_type == WirelessTypeCableFinder) {
        if(go_adc) {
            furi_hal_adc_release(go_adc);
            go_adc = NULL;
        }
        furi_hal_gpio_init(&gpio_ext_pa7, GpioModeAnalog, GpioPullNo, GpioSpeedLow);
    }
    go_touch_detected = false;
    go_touch_hold_until = 0;
    go_view_set_input_callback(app->go_view, NULL, NULL);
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
