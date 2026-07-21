#include "nfc_scan.h"
#include <nfc/nfc.h>
#include <stdlib.h>

// Uses the low-level `Nfc` transport directly (not the protocol-specific
// `nfc_poller`) configured as an ISO14443-3A poller - that's the base
// layer nearly every NFC card/tag answers to, even if we never go on to
// decode anything protocol-specific. NfcEventTypePollerReady means a card
// answered a poll, which is exactly the presence signal we want; anything
// else just means "keep going".

#define NFC_SCORE_DECAY_MS 2000

struct NfcScan {
    Nfc* nfc;
    volatile uint32_t last_hit_tick;
    bool running;
};

static NfcCommand nfc_scan_event_cb(NfcEvent event, void* context) {
    NfcScan* scan = context;
    if(event.type == NfcEventTypePollerReady || event.type == NfcEventTypeFieldOn) {
        scan->last_hit_tick = furi_get_tick();
    }
    return NfcCommandContinue;
}

NfcScan* nfc_scan_alloc(void) {
    NfcScan* scan = malloc(sizeof(NfcScan));
    scan->nfc = nfc_alloc();
    scan->last_hit_tick = 0;
    scan->running = false;
    return scan;
}

void nfc_scan_free(NfcScan* scan) {
    if(scan->running) nfc_scan_stop(scan);
    nfc_free(scan->nfc);
    free(scan);
}

void nfc_scan_start(NfcScan* scan) {
    scan->last_hit_tick = 0;
    nfc_config(scan->nfc, NfcModePoller, NfcTechIso14443a);
    nfc_start(scan->nfc, nfc_scan_event_cb, scan);
    scan->running = true;
}

void nfc_scan_stop(NfcScan* scan) {
    if(!scan->running) return;
    nfc_stop(scan->nfc);
    scan->running = false;
}

uint8_t nfc_scan_poll_score(NfcScan* scan) {
    if(scan->last_hit_tick == 0) return 0;

    uint32_t elapsed_ms =
        (furi_get_tick() - scan->last_hit_tick) * 1000 / furi_kernel_get_tick_frequency();
    if(elapsed_ms >= NFC_SCORE_DECAY_MS) return 0;

    return (uint8_t)(100 - (elapsed_ms * 100 / NFC_SCORE_DECAY_MS));
}
