#include "nfc_scan.h"
#include "applog.h"
#include <nfc/nfc.h>
#include <nfc/nfc_scanner.h>
#include <nfc/nfc_listener.h>
#include <nfc/nfc_device.h>
#include <nfc/helpers/nfc_data_generator.h>
#include <nfc/protocols/nfc_protocol.h>
#include <nfc/protocols/iso14443_3a/iso14443_3a_listener.h>
#include <stdlib.h>

// Log evidence (2026-07-21) showed an early version of this file crashing
// inside nfc_start() on the raw low-level `Nfc` transport - that's the
// internal plumbing the protocol stack is built on, not something a FAP is
// meant to drive directly. Everything here goes through the documented,
// intended-for-apps layers instead.
//
// ---------------------------------------------------------------- Reader
//
// NfcScanner (nfc_scanner.h) - "Once started, it will iterate over all
// available protocols and return a list of one or more detected protocol
// identifiers via a user-provided callback... If no supported cards are in
// the vicinity, the scanning process will continue until stopped
// explicitly." That is exactly the question this screen asks ("is there a
// card near me"), and it's the same engine behind the stock NFC app's read
// screen.
//
// This replaces a hand-rolled NfcPoller pinned to NfcProtocolIso14443_3a.
// That only ever detected ISO14443-3A cards - a perfectly normal ISO15693
// / FeliCa / ST25TB tag held against the Flipper produced nothing at all,
// forever, with no indication why. NfcScanner sweeps every protocol the
// firmware knows.
//
// NfcScanner reports a detection once, then the caller is expected to
// decide what to do next (the stock app stops it and starts a poller). We
// just want a repeating presence signal, so nfc_scan_poll_score() restarts
// the scan shortly after each detection - see NFC_RESCAN_AFTER_HIT_MS.
//
// ------------------------------------------------------------------ Card
//
// Reader mode only ever detects passive tags/cards - it can't detect
// another *reader*, like a phone sitting in a tap-to-pay UI. Two readers
// pointed at each other don't talk at all; a reader only ever talks to a
// card. To get noticed by a phone, the Flipper has to emulate a card
// instead - that's NfcScanModeCard, built on NfcListener ("NFC card
// emulation library"), the same thing behind the stock app's "Emulate"
// screens.
//
// The listener is allocated at the **Iso14443_3a** level, deliberately,
// even though the card data we feed it is generated as a Mifare
// Ultralight. The user callback passed to nfc_listener_start() receives
// the events of the protocol the listener was allocated with, and
// MfUltralightListenerEventType (mf_ultralight_listener.h) has exactly one
// member: MfUltralightListenerEventTypeAuth. That fires only when a reader
// sends PWD_AUTH to a password-protected tag - which a phone polling for a
// card essentially never does. An MfUltralight listener therefore reports
// nothing whatsoever for the case this mode exists to detect. Iso14443_3a
// (iso14443_3a_listener.h) fires FieldOff / Halted / ReceivedStandardFrame
// / ReceivedData, i.e. it actually tells us when a reader is talking to
// us. We still need real card data to answer anticollision with, hence
// generating an Ultralight and pulling its Iso14443_3a parent data back
// out - nfc_data_generator_fill_data() is the same generator the stock app
// uses for "Add Manually".
//
// ------------------------------------------------------- On not logging
//
// Neither callback writes to the SD card, and that is load-bearing rather
// than tidiness. applog() does a file open/write/close per call. The
// previous version of this file called it on every poller error (which the
// ISO14443-3A poller emits ~10x/second whenever no card is present) and on
// every single listener event. Both callbacks run on the NFC worker
// thread, and the listener side is outright real-time: it has to answer a
// reader inside the ISO14443-3A frame delay time, and an SD write there
// blows straight through that budget - the reader gives up and the card is
// never seen. The diagnostics are counters now, summarised at 1Hz from the
// GUI thread by nfc_scan_poll_score().

#define NFC_SCORE_DECAY_MS 2000

// How long after a detection to restart the scanner. Comfortably under
// NFC_SCORE_DECAY_MS so a card held still keeps the score pinned near 100
// instead of sawtoothing down to nothing between re-detections.
#define NFC_RESCAN_AFTER_HIT_MS 700

#define NFC_LOG_INTERVAL_MS 1000

struct NfcScan {
    Nfc* nfc;
    NfcScanner* scanner; // Reader mode
    NfcListener* listener; // Card mode
    NfcDevice* device; // Card mode only - must outlive the listener, owns its data
    NfcScanMode mode;

    volatile uint32_t last_hit_tick;

    // Diagnostics, incremented on the NFC worker thread, read/logged on the
    // GUI thread. Torn reads cost at most an off-by-one in a counter.
    volatile uint32_t detections; // reader: scanner hits / card: reader talked to us
    volatile uint32_t field_off_events; // card mode only: a reader's field went away
    volatile uint32_t last_event_type; // most recent raw event type seen
    volatile uint32_t last_protocol; // reader mode: first protocol detected

    uint32_t rescans; // reader mode: how many times we've restarted the scan
    uint32_t last_log_tick;
    bool running;
};

static uint32_t nfc_elapsed_ms_since(uint32_t tick) {
    // 64-bit intermediate: at 1kHz ticks a 32-bit `elapsed * 1000` wraps
    // after only ~71 minutes.
    uint32_t elapsed_ticks = furi_get_tick() - tick;
    return (uint32_t)(((uint64_t)elapsed_ticks * 1000) / furi_kernel_get_tick_frequency());
}

static void nfc_scan_scanner_cb(NfcScannerEvent event, void* context) {
    NfcScan* scan = context;
    if(event.type != NfcScannerEventTypeDetected) return;

    scan->last_hit_tick = furi_get_tick();
    scan->detections++;
    if(event.data.protocol_num > 0 && event.data.protocols) {
        scan->last_protocol = (uint32_t)event.data.protocols[0];
    }
}

static NfcCommand nfc_scan_listener_cb(NfcGenericEvent event, void* context) {
    NfcScan* scan = context;
    const Iso14443_3aListenerEvent* iso_event = event.event_data;
    if(!iso_event) return NfcCommandContinue;

    scan->last_event_type = (uint32_t)iso_event->type;

    // FieldOff is the *trailing* edge - it means a reader was here and has
    // now gone, so scoring it would keep the bar up after the reader left.
    // Everything else means a reader is actively talking to us right now.
    if(iso_event->type == Iso14443_3aListenerEventTypeFieldOff) {
        scan->field_off_events++;
    } else {
        scan->last_hit_tick = furi_get_tick();
        scan->detections++;
    }

    return NfcCommandContinue;
}

NfcScan* nfc_scan_alloc(void) {
    NfcScan* scan = malloc(sizeof(NfcScan));
    scan->scanner = NULL;
    scan->listener = NULL;
    scan->device = NULL;
    scan->mode = NfcScanModeReader;
    scan->last_hit_tick = 0;
    scan->detections = 0;
    scan->field_off_events = 0;
    scan->last_event_type = 0;
    scan->last_protocol = 0;
    scan->rescans = 0;
    scan->last_log_tick = 0;
    scan->running = false;

    applog("nfc_scan_alloc: calling nfc_alloc()");
    scan->nfc = nfc_alloc();
    applog("nfc_scan_alloc: nfc_alloc() returned %s", scan->nfc ? "non-null" : "NULL");

    return scan;
}

void nfc_scan_free(NfcScan* scan) {
    if(scan->running) nfc_scan_stop(scan);
    if(scan->nfc) {
        applog("nfc_scan_free: calling nfc_free");
        nfc_free(scan->nfc);
        applog("nfc_scan_free: nfc_free returned");
    }
    free(scan);
}

void nfc_scan_start(NfcScan* scan, NfcScanMode mode) {
    applog("nfc_scan_start: mode=%d", mode);
    scan->last_hit_tick = 0;
    scan->detections = 0;
    scan->field_off_events = 0;
    scan->last_event_type = 0;
    scan->last_protocol = 0;
    scan->rescans = 0;
    scan->last_log_tick = 0;
    scan->mode = mode;

    if(!scan->nfc) {
        applog("nfc_scan_start: scan->nfc is NULL (alloc failed earlier) - aborting");
        return;
    }

    if(mode == NfcScanModeReader) {
        applog("nfc_scan_start: calling nfc_scanner_alloc");
        scan->scanner = nfc_scanner_alloc(scan->nfc);
        applog(
            "nfc_scan_start: nfc_scanner_alloc returned %s", scan->scanner ? "non-null" : "NULL");
        if(!scan->scanner) return;

        nfc_scanner_start(scan->scanner, nfc_scan_scanner_cb, scan);
        applog("nfc_scan_start: nfc_scanner_start returned");
    } else {
        applog("nfc_scan_start: calling nfc_device_alloc + nfc_data_generator_fill_data");
        scan->device = nfc_device_alloc();
        nfc_data_generator_fill_data(NfcDataGeneratorTypeMfUltralight, scan->device);

        NfcProtocol dev_protocol = nfc_device_get_protocol(scan->device);
        applog("nfc_scan_start: generated device protocol=%d", dev_protocol);

        // nfc_device_get_data() crashes outright (rather than returning
        // NULL) if the requested protocol isn't in this device's hierarchy,
        // so check before asking rather than after. MfUltralight is built
        // on Iso14443_3a, so this holds - but it's cheap insurance against
        // the generator type above ever being changed to something that
        // isn't.
        if(dev_protocol == NfcProtocolInvalid ||
           !nfc_protocol_has_parent(dev_protocol, NfcProtocolIso14443_3a)) {
            applog(
                "nfc_scan_start: generated device isn't Iso14443_3a-based (protocol=%d) - aborting",
                dev_protocol);
            nfc_device_free(scan->device);
            scan->device = NULL;
            return;
        }
        const NfcDeviceData* data = nfc_device_get_data(scan->device, NfcProtocolIso14443_3a);

        // Iso14443_3a, NOT MfUltralight - see the big comment at the top of
        // this file. An MfUltralight listener only ever reports PWD_AUTH,
        // which is not a thing a phone polling for a card sends.
        applog("nfc_scan_start: calling nfc_listener_alloc(Iso14443_3a)");
        scan->listener = nfc_listener_alloc(scan->nfc, NfcProtocolIso14443_3a, data);
        applog(
            "nfc_scan_start: nfc_listener_alloc returned %s",
            scan->listener ? "non-null" : "NULL");
        if(!scan->listener) {
            nfc_device_free(scan->device);
            scan->device = NULL;
            return;
        }

        nfc_listener_start(scan->listener, nfc_scan_listener_cb, scan);
        applog("nfc_scan_start: nfc_listener_start returned");
    }

    scan->running = true;
}

void nfc_scan_stop(NfcScan* scan) {
    if(!scan->running) return;

    applog(
        "nfc_scan_stop: mode=%d detections=%lu field_off=%lu rescans=%lu",
        scan->mode,
        (unsigned long)scan->detections,
        (unsigned long)scan->field_off_events,
        (unsigned long)scan->rescans);

    if(scan->scanner) {
        nfc_scanner_stop(scan->scanner);
        nfc_scanner_free(scan->scanner);
        scan->scanner = NULL;
    }
    if(scan->listener) {
        nfc_listener_stop(scan->listener);
        nfc_listener_free(scan->listener);
        scan->listener = NULL;
    }
    if(scan->device) {
        nfc_device_free(scan->device);
        scan->device = NULL;
    }

    scan->running = false;
}

// Reader mode only. NfcScanner reports a detection and then considers its
// job done; we want presence reported continuously, so kick it off again.
// Called from nfc_scan_poll_score() - i.e. the GUI thread - deliberately,
// never from the scanner callback: nfc_scanner_stop() joins the scanner's
// own worker thread, so calling it from inside that thread's callback
// would deadlock.
static void nfc_scan_rescan_if_due(NfcScan* scan) {
    if(!scan->running || scan->mode != NfcScanModeReader || !scan->scanner) return;
    // Never detected anything yet: leave the scan alone. It's still
    // sweeping protocols, and restarting it would send it back to the
    // start of that sweep - potentially never reaching the protocol the
    // card in front of it actually speaks.
    if(scan->last_hit_tick == 0) return;
    if(nfc_elapsed_ms_since(scan->last_hit_tick) < NFC_RESCAN_AFTER_HIT_MS) return;

    nfc_scanner_stop(scan->scanner);
    nfc_scanner_start(scan->scanner, nfc_scan_scanner_cb, scan);
    scan->rescans++;
}

static void nfc_scan_log_if_due(NfcScan* scan) {
    if(scan->last_log_tick != 0 && nfc_elapsed_ms_since(scan->last_log_tick) < NFC_LOG_INTERVAL_MS)
        return;
    scan->last_log_tick = furi_get_tick();

    applog(
        "nfc poll: mode=%d detections=%lu age=%lums field_off=%lu rescans=%lu last_event=%lu "
        "last_proto=%lu",
        scan->mode,
        (unsigned long)scan->detections,
        (unsigned long)(scan->last_hit_tick ? nfc_elapsed_ms_since(scan->last_hit_tick) : 0),
        (unsigned long)scan->field_off_events,
        (unsigned long)scan->rescans,
        (unsigned long)scan->last_event_type,
        (unsigned long)scan->last_protocol);
}

uint8_t nfc_scan_poll_score(NfcScan* scan) {
    if(!scan->running) return 0;

    nfc_scan_rescan_if_due(scan);
    nfc_scan_log_if_due(scan);

    if(scan->last_hit_tick == 0) return 0;

    uint32_t elapsed_ms = nfc_elapsed_ms_since(scan->last_hit_tick);
    if(elapsed_ms >= NFC_SCORE_DECAY_MS) return 0;

    return (uint8_t)(100 - (elapsed_ms * 100 / NFC_SCORE_DECAY_MS));
}
