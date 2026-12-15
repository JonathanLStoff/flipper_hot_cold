#include "signal_source.h"
#include "subghz_scan.h"
#include "infrared_scan.h"
#include "rfid_scan.h"
#include "nfc_scan.h"
#include "ble_scan.h"
#include "applog.h"
#include <stdlib.h>
#include <string.h>

// How often we re-request `list -a` while tracking WiFi. The Go screen
// ticks at ~100ms, but that's far too fast to be asking an ESP32 for a
// full AP dump over a 115200 UART - the replies pile up faster than the
// worker drains them and the reading stops moving. One request per second
// is the sweet spot: fast enough that the dBm tracks you walking around,
// slow enough that Marauder's command parser keeps up.
#define ESP32_TRACK_POLL_INTERVAL_MS 1000

// Nothing at all back from the board for this long means whatever's on
// screen is meaningless - fall back to "--" rather than leaving a frozen
// number that still looks live.
#define ESP32_READING_TIMEOUT_MS 5000

// Marauder's live fox-hunt push is the only thing that makes an AP's RSSI
// actually move (see the big comment in esp32_uart.h). If we go this long
// without one, `foxhunt -w` never took - or has since died - and tracking
// needs re-issuing. Kept comfortably longer than a beacon interval (~100ms
// typical, and the board only prints on a >1dBm change) so a target that's
// merely sitting still doesn't trigger a pointless restart.
#define ESP32_LIVE_SILENCE_MS 5000

struct SignalSource {
    Esp32Uart* esp32; // not owned
    SignalSourceConfig config;
    bool running;

    // WiFi only. Filled in by the esp32_uart RSSI callback, which runs on
    // the UART worker thread - keep these simple enough that a torn read
    // is harmless (we just show a stale reading for one tick). Read
    // straight out by signal_source_poll() on every ~100ms Go tick: the
    // board pushes live readings whenever it has them, so there's no
    // reason to make the display wait on our own polling interval.
    volatile int8_t esp32_last_rssi;
    volatile bool esp32_has_reading;
    volatile uint32_t esp32_last_update_tick; // any source, for staleness
    volatile uint32_t esp32_last_live_tick; // Esp32RssiSourceLive only; 0 = never

    uint32_t esp32_last_poll_tick; // last outgoing `list -a`; 0 = poll now
    uint32_t esp32_track_started_tick; // when tracking was (re-)issued

    BleScan* ble;
    SubghzScan* subghz;
    InfraredScan* infrared;
    RfidScan* rfid;
    NfcScan* nfc;
};

// 64-bit intermediate so a long Go session can't wrap the multiply: at
// 1kHz ticks, `elapsed * 1000` overflows 32 bits after only ~71 minutes.
static uint32_t elapsed_ms_since(uint32_t tick) {
    uint32_t elapsed_ticks = furi_get_tick() - tick;
    return (uint32_t)(((uint64_t)elapsed_ticks * 1000) / furi_kernel_get_tick_frequency());
}

// esp32_uart already filters to only our current tracking target (by
// Marauder list index for `list -a` rows, by essid for the live stream)
// before this ever fires - see esp32_uart_wifi_track_ap_start().
static void signal_source_on_rssi(int8_t rssi, Esp32RssiSource rssi_source, void* context) {
    SignalSource* source = context;
    uint32_t now = furi_get_tick();
    source->esp32_last_rssi = rssi;
    // Timestamp before the flag: the Go thread reads the flag first and
    // only then trusts the tick, so publishing them the other way round
    // would let it briefly pair "we have a reading" with a stale (0) tick
    // and judge a perfectly fresh value timed out.
    source->esp32_last_update_tick = now;
    source->esp32_has_reading = true;
    // Only a live push proves the board is still actively watching this AP;
    // `list -a` will happily keep echoing the same write-once number back
    // at us forever after fox-hunt has died.
    if(rssi_source == Esp32RssiSourceLive) {
        source->esp32_last_live_tick = now ? now : 1; // 0 is the "never" sentinel
    }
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
    source->esp32_last_update_tick = 0;
    source->esp32_last_live_tick = 0;
    source->esp32_last_poll_tick = 0; // makes the first `list -a` go out immediately
    source->esp32_track_started_tick = furi_get_tick();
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
    case WirelessTypeCableFinder:
        source->subghz = subghz_scan_alloc();
        subghz_scan_start(
            source->subghz,
            config->type == WirelessTypeCableFinder ? 433920000 : config->frequency);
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
    case WirelessTypeCableFinder:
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

bool signal_source_wifi_stream_stalled(SignalSource* source) {
    if(!source->running || source->config.type != WirelessTypeWifi) return false;
    // Measure from the last live push, or from when tracking was issued if
    // there's never been one - the "never started" and "started then died"
    // cases want the same retry.
    uint32_t since =
        source->esp32_last_live_tick ? source->esp32_last_live_tick : source->esp32_track_started_tick;
    return elapsed_ms_since(since) >= ESP32_LIVE_SILENCE_MS;
}

void signal_source_wifi_retry_tracking(SignalSource* source) {
    if(!source->running || source->config.type != WirelessTypeWifi) return;

    Esp32TrackStats stats;
    esp32_uart_get_track_stats(source->esp32, &stats);
    applog(
        "wifi retry: no live fox-hunt push for >=%dms (live=%lu list=%lu) - re-issuing foxhunt -w %s",
        ESP32_LIVE_SILENCE_MS,
        (unsigned long)stats.live_rssi_lines,
        (unsigned long)stats.list_rssi_rows,
        source->config.target_selector);

    // Re-send the tracking commands only. Deliberately NOT a stop/start:
    // that would clear esp32_has_reading and blink the screen back to "--"
    // every few seconds on a board where fox-hunt simply never works,
    // throwing away a fallback reading that's still better than nothing.
    source->esp32_track_started_tick = furi_get_tick();
    esp32_uart_wifi_track_ap_start(
        source->esp32,
        source->config.target_selector,
        source->config.target_name,
        (uint8_t)source->config.channel);
}

SignalReading signal_source_poll(SignalSource* source) {
    SignalReading reading = {0};

    switch(source->config.type) {
    case WirelessTypeWifi: {
        // Two independent clocks here, and conflating them is what used to
        // make the number look frozen:
        //
        //  - the *request* clock (this block) - a `list -a` every second,
        //    because asking the board for a fresh dump is a UART round trip
        //    and can't run at the Go screen's 100ms tick rate;
        //  - the *display*, below - not throttled at all, because the board
        //    also pushes live fox-hunt readings on its own schedule and
        //    there's no reason to sit on one until our next request is due.
        //
        // Previously a single 2s throttle gated both, and worse, it
        // snapshotted the RSSI in the same breath as sending `list -a` -
        // i.e. before the reply it had just asked for could possibly have
        // arrived - so every reading reached the screen a full cycle late.
        if(source->esp32_last_poll_tick == 0 ||
           elapsed_ms_since(source->esp32_last_poll_tick) >= ESP32_TRACK_POLL_INTERVAL_MS) {
            source->esp32_last_poll_tick = furi_get_tick();
            esp32_uart_wifi_track_poll(source->esp32);

            // One log line per second, with everything needed to tell the
            // two failure modes apart: live=0 climbing list>0 means
            // `foxhunt -w` never took and we're staring at a write-once
            // number; both at 0 means nothing is coming back at all.
            Esp32TrackStats stats;
            esp32_uart_get_track_stats(source->esp32, &stats);
            applog(
                "wifi poll: rssi=%d has=%d age=%lums live=%lu(%lums ago) list=%lu mismatch=%lu "
                "unparsed=%lu last=%s",
                source->esp32_last_rssi,
                source->esp32_has_reading,
                (unsigned long)(source->esp32_has_reading ?
                                    elapsed_ms_since(source->esp32_last_update_tick) :
                                    0),
                (unsigned long)stats.live_rssi_lines,
                (unsigned long)(source->esp32_last_live_tick ?
                                    elapsed_ms_since(source->esp32_last_live_tick) :
                                    0),
                (unsigned long)stats.list_rssi_rows,
                (unsigned long)stats.essid_mismatches,
                (unsigned long)stats.unparsed_lines,
                stats.last_unparsed);
        }

        // Whatever the UART worker last recorded, every tick. A reading
        // that's gone quiet for ESP32_READING_TIMEOUT_MS stops counting as
        // valid so the screen shows "--" instead of a stale number.
        bool fresh = source->esp32_has_reading &&
                     elapsed_ms_since(source->esp32_last_update_tick) < ESP32_READING_TIMEOUT_MS;
        reading.is_dbm = true;
        reading.valid = fresh;
        reading.value = source->esp32_last_rssi;
        snprintf(
            reading.label,
            sizeof(reading.label),
            "%s",
            source->config.target_name[0] != '\0' ? source->config.target_name : "(hidden network)");
        break;
    }

    case WirelessTypeBluetooth: {
        float rssi = ble_scan_poll_rssi(source->ble);
        reading.is_dbm = true;
        reading.valid = ble_scan_is_supported();
        reading.value = (int32_t)rssi;
        uint8_t channel = ble_scan_current_channel(source->ble);
        snprintf(reading.label, sizeof(reading.label), "adv channel %u", channel);
        break;
    }

    case WirelessTypeSubGhz:
    case WirelessTypeCableFinder: {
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
        // False only if the IR peripheral was busy at start - a permanent
        // 0% would look like "nothing nearby" rather than "not listening".
        reading.valid = infrared_scan_is_running(source->infrared);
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
        // Same reasoning as Infrared above: false only if the NFC hardware
        // couldn't be taken over, so a permanent 0% doesn't masquerade as
        // "nothing nearby".
        reading.valid = nfc_scan_is_running(source->nfc);
        reading.value = nfc_scan_poll_score(source->nfc);
        snprintf(
            reading.label,
            sizeof(reading.label),
            "%s",
            source->config.nfc_mode == NfcScanModeReader ? "waiting for a reader" :
                                                           "13.56MHz field");
        break;

    default:
        break;
    }

    return reading;
}
