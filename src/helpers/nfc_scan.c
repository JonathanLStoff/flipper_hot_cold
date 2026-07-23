#include "nfc_scan.h"
#include "applog.h"
#include <nfc/nfc.h>
#include <nfc/nfc_poller.h>
#include <nfc/nfc_listener.h>
#include <nfc/nfc_device.h>
#include <nfc/helpers/nfc_data_generator.h>
#include <nfc/protocols/iso14443_3a/iso14443_3a_poller.h>
#include <stdlib.h>

// Log evidence (2026-07-21) showed the crash was inside nfc_start() on the
// raw low-level `Nfc` transport - that's the internal plumbing NfcPoller
// itself is built on, not something a FAP is meant to drive directly.
// This uses `NfcPoller` instead, the documented, intended-for-apps layer
// ("Once started, it will try to activate and read a card using the
// designated protocol" - lib/nfc/nfc_poller.h) - the same one behind the
// stock NFC app's card-reading screens. Iso14443_3a is the base layer
// nearly every NFC card/tag answers to, even if we never decode anything
// protocol-specific past that. Iso14443_3aPollerEventTypeReady means a
// card answered - exactly the presence signal we want.
//
// Reader mode (NfcScanModeReader, above) only ever detects passive
// tags/cards - it can't detect another *reader*, like a phone sitting in
// a tap-to-pay UI. Two readers pointed at each other don't talk to one
// another at all; a reader only ever talks to a card. To get the
// Flipper noticed by a phone's reader, it has to emulate being a card
// instead - that's NfcScanModeCard, built on `NfcListener` ("NFC card
// emulation library" - lib/nfc/nfc_listener.h), the same thing behind the
// stock NFC app's "Emulate" screens. It needs actual (even if synthetic)
// card data to emulate, not just protocol/UID bytes we make up by hand -
// `nfc_data_generator_fill_data()` is the same generator the stock app
// uses for its "Add Manually" flow, so we borrow it to fill a plain
// Mifare Ultralight card (about as simple/universally-readable a card as
// exists) into a throwaway `NfcDevice`. Once the listener's running, any
// event it fires at all means a reader just activated/talked to us -
// exactly the presence signal we want, so the callback doesn't bother
// distinguishing event types the way the poller callback does.

#define NFC_SCORE_DECAY_MS 2000

struct NfcScan {
    Nfc* nfc;
    NfcPoller* poller;
    NfcListener* listener;
    NfcDevice* device; // Card mode only - must outlive the listener, owns its data
    NfcScanMode mode;
    volatile uint32_t last_hit_tick;
    bool running;
};

static NfcCommand nfc_scan_poller_cb(NfcGenericEvent event, void* context) {
    NfcScan* scan = context;
    const Iso14443_3aPollerEvent* iso_event = event.event_data;
    if(iso_event && iso_event->type == Iso14443_3aPollerEventTypeReady) {
        scan->last_hit_tick = furi_get_tick();
    } else if(iso_event && iso_event->type == Iso14443_3aPollerEventTypeError && iso_event->data) {
        // Was previously silently ignored - if a card is nearby but never
        // registers, this tells us whether the poller even attempted
        // activation and failed, vs never seeing anything at all.
        applog("nfc_scan: poller error, code=%d", iso_event->data->error);
    }
    return NfcCommandContinue;
}

static NfcCommand nfc_scan_listener_cb(NfcGenericEvent event, void* context) {
    NfcScan* scan = context;
    // Any event at all from the listener means a reader just did
    // something to us (field on, selected us, sent a command...) - we
    // don't care which, just that one is there.
    scan->last_hit_tick = furi_get_tick();
    applog("nfc_scan: listener event, protocol=%d", event.protocol);
    return NfcCommandContinue;
}

NfcScan* nfc_scan_alloc(void) {
    NfcScan* scan = malloc(sizeof(NfcScan));
    scan->last_hit_tick = 0;
    scan->running = false;
    scan->poller = NULL;
    scan->listener = NULL;
    scan->device = NULL;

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
    scan->mode = mode;

    if(!scan->nfc) {
        applog("nfc_scan_start: scan->nfc is NULL (alloc failed earlier) - aborting");
        return;
    }

    if(mode == NfcScanModeReader) {
        applog("nfc_scan_start: calling nfc_poller_alloc(Iso14443_3a)");
        scan->poller = nfc_poller_alloc(scan->nfc, NfcProtocolIso14443_3a);
        applog("nfc_scan_start: nfc_poller_alloc returned %s", scan->poller ? "non-null" : "NULL");
        if(!scan->poller) return;

        applog("nfc_scan_start: calling nfc_poller_start");
        nfc_poller_start(scan->poller, nfc_scan_poller_cb, scan);
        applog("nfc_scan_start: nfc_poller_start returned");
    } else {
        applog("nfc_scan_start: calling nfc_device_alloc + nfc_data_generator_fill_data");
        scan->device = nfc_device_alloc();
        nfc_data_generator_fill_data(NfcDataGeneratorTypeMfUltralight, scan->device);

        NfcProtocol protocol = nfc_device_get_protocol(scan->device);
        applog("nfc_scan_start: generated device protocol=%d", protocol);
        if(protocol == NfcProtocolInvalid) {
            applog("nfc_scan_start: generated device has no valid protocol - aborting");
            nfc_device_free(scan->device);
            scan->device = NULL;
            return;
        }
        // nfc_device_get_data() crashes outright if `protocol` isn't
        // actually in this device's hierarchy - we just got it *from* the
        // device above, so that's not possible here, but the crash-not-
        // NULL contract is worth calling out given it bit an earlier
        // version of the NFC reader path (nfc_scan.c's original raw `Nfc`
        // crash, before it was switched to NfcPoller/NfcListener).
        const NfcDeviceData* data = nfc_device_get_data(scan->device, protocol);

        applog("nfc_scan_start: calling nfc_listener_alloc(MfUltralight)");
        scan->listener = nfc_listener_alloc(scan->nfc, protocol, data);
        applog(
            "nfc_scan_start: nfc_listener_alloc returned %s",
            scan->listener ? "non-null" : "NULL");
        if(!scan->listener) {
            nfc_device_free(scan->device);
            scan->device = NULL;
            return;
        }

        applog("nfc_scan_start: calling nfc_listener_start");
        nfc_listener_start(scan->listener, nfc_scan_listener_cb, scan);
        applog("nfc_scan_start: nfc_listener_start returned");
    }

    scan->running = true;
}

void nfc_scan_stop(NfcScan* scan) {
    if(!scan->running) return;

    if(scan->poller) {
        applog("nfc_scan_stop: calling nfc_poller_stop");
        nfc_poller_stop(scan->poller);
        applog("nfc_scan_stop: nfc_poller_stop returned");
        nfc_poller_free(scan->poller);
        scan->poller = NULL;
    }
    if(scan->listener) {
        applog("nfc_scan_stop: calling nfc_listener_stop");
        nfc_listener_stop(scan->listener);
        applog("nfc_scan_stop: nfc_listener_stop returned");
        nfc_listener_free(scan->listener);
        scan->listener = NULL;
    }
    if(scan->device) {
        nfc_device_free(scan->device);
        scan->device = NULL;
    }

    scan->running = false;
}

uint8_t nfc_scan_poll_score(NfcScan* scan) {
    if(scan->last_hit_tick == 0) return 0;

    uint32_t elapsed_ms =
        (furi_get_tick() - scan->last_hit_tick) * 1000 / furi_kernel_get_tick_frequency();
    if(elapsed_ms >= NFC_SCORE_DECAY_MS) return 0;

    return (uint8_t)(100 - (elapsed_ms * 100 / NFC_SCORE_DECAY_MS));
}
