#include "signal_source.h"
#include "subghz_scan.h"
#include "infrared_scan.h"
#include "rfid_scan.h"
#include "nfc_scan.h"
#include "ble_scan.h"
#include "applog.h"
#include <stdlib.h>
#include <string.h>

// WiFi is driven through the ESP32 over UART - hammering it every ~100ms
// (the Go screen's tick rate) floods Marauder's serial command parser and
// the RSSI stops updating, so the outgoing `list -a` polls and the value
// actually displayed are throttled to this interval instead.
#define ESP32_REPORT_INTERVAL_MS 2000

struct SignalSource {
    Esp32Uart* esp32; // not owned
    SignalSourceConfig config;
    bool running;

    // WiFi only. Filled in by the esp32_uart RSSI callback, which runs on
    // the UART worker thread - keep these simple enough that a torn read
    // is harmless (we just show a stale reading for one tick). Updated
    // live, as often as the board actually reports something.
    volatile int8_t esp32_last_rssi;
    volatile bool esp32_has_reading;

    // The throttled snapshot actually returned by signal_source_poll() -
    // only refreshed from the fields above once per ESP32_REPORT_INTERVAL_MS.
    int8_t esp32_reported_rssi;
    bool esp32_has_reported_reading;
    uint32_t esp32_last_report_tick;

    BleScan* ble;
    SubghzScan* subghz;
    InfraredScan* infrared;
    RfidScan* rfid;
    NfcScan* nfc;
};

// esp32_uart already filters to only our current tracking target (by
// Marauder list index) before this ever fires - see
// esp32_uart_wifi_track_ap_start().
static void signal_source_on_rssi(int8_t rssi, void* context) {
    SignalSource* source = context;
    source->esp32_last_rssi = rssi;
    source->esp32_has_reading = true;
}

// Returns true (and resets the interval) at most once every
// ESP32_REPORT_INTERVAL_MS - used to throttle both the outgoing WiFi
// `list -a` polls and how often the displayed WiFi value updates.
static bool esp32_report_due(SignalSource* source) {
    uint32_t now = furi_get_tick();
    if(source->esp32_last_report_tick != 0) {
        uint32_t elapsed_ms =
            (now - source->esp32_last_report_tick) * 1000 / furi_kernel_get_tick_frequency();
        if(elapsed_ms < ESP32_REPORT_INTERVAL_MS) return false;
    }
    source->esp32_last_report_tick = now;
    return true;
}

SignalSource* signal_source_alloc(Esp32Uart* esp32) {
    SignalSource* source = malloc(sizeof(SignalSource));
    memset(source, 0, sizeof(SignalSource));
    source->esp32 = esp32;
    return source;
}

void signal_source_free(SignalSource* source) {
    signal_source_stop(source);
    free(source);
}

void signal_source_start(SignalSource* source, const SignalSourceConfig* config) {
    applog(
        "signal_source_start: type=%d selector=%s name=%s channel=%d freq=%lu",
        config->type,
        config->target_selector,
        config->target_name,
        config->channel,
        (unsigned long)config->frequency);

    source->config = *config;
    source->esp32_has_reading = false;
    source->esp32_has_reported_reading = false;
    source->esp32_last_report_tick = 0;
    source->running = true;

    switch(config->type) {
    case WirelessTypeWifi:
        esp32_uart_set_rssi_callback(source->esp32, signal_source_on_rssi, source);
        esp32_uart_wifi_track_ap_start(
            source->esp32, config->target_selector, config->target_name, (uint8_t)config->channel);
        break;
    case WirelessTypeBluetooth:
        source->ble = ble_scan_alloc();
        ble_scan_start(source->ble, config->channel);
        break;
    case WirelessTypeSubGhz:
        source->subghz = subghz_scan_alloc();
        subghz_scan_start(source->subghz, config->frequency);
        break;
    case WirelessTypeInfrared:
        source->infrared = infrared_scan_alloc();
        infrared_scan_start(source->infrared, config->ir_mode);
        break;
    case WirelessTypeRfid:
        source->rfid = rfid_scan_alloc();
        rfid_scan_start(source->rfid);
        break;
    case WirelessTypeNfc:
        source->nfc = nfc_scan_alloc();
        nfc_scan_start(source->nfc, config->nfc_mode);
        break;
    default:
        break;
    }
}

void signal_source_stop(SignalSource* source) {
    if(!source->running) return;
    applog("signal_source_stop: type=%d", source->config.type);
    source->running = false;

    switch(source->config.type) {
    case WirelessTypeWifi:
        esp32_uart_stop(source->esp32);
        esp32_uart_set_rssi_callback(source->esp32, NULL, NULL);
        break;
    case WirelessTypeBluetooth:
        if(source->ble) {
            ble_scan_free(source->ble);
            source->ble = NULL;
        }
        break;
    case WirelessTypeSubGhz:
        if(source->subghz) {
            subghz_scan_free(source->subghz);
            source->subghz = NULL;
        }
        break;
    case WirelessTypeInfrared:
        if(source->infrared) {
            infrared_scan_free(source->infrared);
            source->infrared = NULL;
        }
        break;
    case WirelessTypeRfid:
        if(source->rfid) {
            rfid_scan_free(source->rfid);
            source->rfid = NULL;
        }
        break;
    case WirelessTypeNfc:
        if(source->nfc) {
            nfc_scan_free(source->nfc);
            source->nfc = NULL;
        }
        break;
    default:
        break;
    }
}

SignalReading signal_source_poll(SignalSource* source) {
    SignalReading reading = {0};

    switch(source->config.type) {
    case WirelessTypeWifi:
        // Marauder's `foxhunt` only drives its own screen, not serial, so
        // we have to actively re-request `list -a` and read the AP's row
        // back out of it - see esp32_uart_wifi_track_poll(). Throttled to
        // ESP32_REPORT_INTERVAL_MS so we're not flooding the UART link on
        // every ~100ms Go-screen tick.
        if(esp32_report_due(source)) {
            esp32_uart_wifi_track_poll(source->esp32);
            source->esp32_reported_rssi = source->esp32_last_rssi;
            source->esp32_has_reported_reading = source->esp32_has_reading;
            applog(
                "signal_source_poll(wifi): has_reading=%d rssi=%d",
                source->esp32_has_reported_reading,
                source->esp32_reported_rssi);
        }
        reading.is_dbm = true;
        reading.valid = source->esp32_has_reported_reading;
        reading.value = source->esp32_reported_rssi;
        snprintf(
            reading.label,
            sizeof(reading.label),
            "%s",
            source->config.target_name[0] != '\0' ? source->config.target_name : "(hidden network)");
        break;

    case WirelessTypeBluetooth: {
        float rssi = ble_scan_poll_rssi(source->ble);
        reading.is_dbm = true;
        reading.valid = ble_scan_is_supported();
        reading.value = (int32_t)rssi;
        uint8_t channel = ble_scan_current_channel(source->ble);
        snprintf(reading.label, sizeof(reading.label), "adv channel %u", channel);
        break;
    }

    case WirelessTypeSubGhz: {
        float rssi = subghz_scan_poll_rssi(source->subghz);
        reading.is_dbm = true;
        reading.valid = true;
        reading.value = (int32_t)rssi;
        uint32_t freq = subghz_scan_current_frequency(source->subghz);
        snprintf(
            reading.label,
            sizeof(reading.label),
            "%lu.%03lu MHz",
            (unsigned long)(freq / 1000000),
            (unsigned long)((freq / 1000) % 1000));
        break;
    }

    case WirelessTypeInfrared:
        reading.is_dbm = false;
        reading.valid = true;
        reading.value = infrared_scan_poll_score(source->infrared);
        snprintf(
            reading.label,
            sizeof(reading.label),
            "%s",
            source->config.ir_mode == IrModeData ? "decoded IR data" : "any IR activity");
        break;

    case WirelessTypeRfid:
        reading.is_dbm = false;
        reading.valid = true;
        reading.value = rfid_scan_poll_score(source->rfid);
        snprintf(reading.label, sizeof(reading.label), "125kHz field");
        break;

    case WirelessTypeNfc:
        reading.is_dbm = false;
        reading.valid = true;
        reading.value = nfc_scan_poll_score(source->nfc);
        snprintf(
            reading.label,
            sizeof(reading.label),
            "%s",
            source->config.nfc_mode == NfcScanModeCard ? "waiting for a reader" : "13.56MHz field");
        break;

    default:
        break;
    }

    return reading;
}
