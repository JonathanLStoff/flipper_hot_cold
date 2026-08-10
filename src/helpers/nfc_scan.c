#include "nfc_scan.h"
#include "applog.h"
#include <furi_hal_nfc.h>
#include <nfc/nfc.h>
#include <nfc/nfc_scanner.h>
#include <nfc/protocols/nfc_protocol.h>
#include <stdlib.h>

// Log evidence (2026-07-21) showed an early version of this file crashing
// inside nfc_start() on the raw low-level `Nfc` transport - that's the
// internal plumbing the protocol stack is built on, not something a FAP is
// meant to drive directly. Reader mode below goes through the documented,
// intended-for-apps layer instead; card mode talks to furi_hal_nfc, which
// is a different thing entirely (see below).
//
// Both modes are named for what they HUNT, not for the role the Flipper
// plays while hunting - see the enum comment in nfc_scan.h.
//
// ------------------------------------------------------------------ Card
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
// NfcScanner reports a detection once and is then spent - the stock app's
// answer is to stop it and start a poller. We want the question asked over
// and over instead, so each sweep is one "check" and every check gets a
// brand new scanner - see nfc_scan_restart_session_if_due().
//
// ---------------------------------------------------------------- Reader
//
// Card mode only ever detects passive tags/cards - it can't detect a
// *reader*, like a phone sitting in a tap-to-pay UI. Two readers pointed at
// each other don't talk at all; a reader only ever talks to a card. So
// reader mode answers the opposite question: is something out there
// energizing the 13.56MHz band at me?
//
// This used to be built on NfcListener - emulate a Mifare Ultralight and
// score the Iso14443_3a listener events a reader's anticollision produces.
// It worked only in the narrow case where the reader (a) polled with
// ISO14443-3A specifically, and (b) got far enough through anticollision to
// address us. A terminal sweeping type B / ISO15693 / FeliCa, or one that
// simply energizes its field without completing an exchange, registered
// nothing. It was also the worst kind of code to have on a hot path: the
// listener has to answer inside the ISO14443-3A frame delay time, so the
// callback was hard real-time, and it made the Flipper *transmit* - loudly
// announcing itself to the very reader we're trying to quietly walk toward.
//
// What reader mode uses now is the ST25R3916's external field detector, via
// furi_hal_nfc_field_detect_start() / furi_hal_nfc_field_is_present(). It's
// a hardware bit: set whenever a carrier of sufficient strength is present,
// regardless of protocol, without us emitting anything at all. Same
// approach as the nfc_canary app, and the same reason - the question
// "is a reader nearby" is an RF question, not a protocol question.
//
// The catch, and the part that isn't obvious: readers do NOT emit a steady
// carrier. Phones in reader mode pulse the field in bursts while polling,
// and terminals gap theirs between anticollision attempts. Debouncing the
// bit symmetrically is the wrong filter - it never holds still long enough,
// so a real reader reads as noise and the score sits near zero while you're
// standing right next to it. Hence the asymmetric latch in the worker
// below: trigger on a short rising pulse, then stay latched until the field
// has been *continuously* absent for NFC_FIELD_HOLDOFF_MS, which collapses a
// whole burst train into one continuous "reader is here".
//
// Note this cannot get stuck the way a stale detection can: the latch is
// driven by a live hardware bit every 20ms, so walking away drops it after
// exactly one hold-off.
//
// ------------------------------------------------------- On not logging
//
// Neither the scanner callback nor the field worker writes to the SD card,
// and that is load-bearing rather than tidiness. applog() does a file
// open/write/close per call. An earlier version called it on every poller
// error (which the ISO14443-3A poller emits ~10x/second whenever no card is
// present) and on every single listener event, from the NFC worker thread.
// The field worker here wakes 50x/second and its thread is deliberately
// sized for arithmetic, not for the storage stack. The diagnostics are
// counters, summarised at 1Hz from the GUI thread by nfc_scan_poll_score().

#define NFC_SCORE_DECAY_MS 2000

// Card mode. One NfcScanner session = one check. Floor on how often a spent
// session is replaced, so a card sitting against the antenna doesn't churn
// through scanner allocations ten times a second. Comfortably under
// NFC_SCORE_DECAY_MS so a card held still keeps the score pinned near 100
// instead of sawtoothing down to nothing between re-detections.
#define NFC_SESSION_MIN_MS 300

// Ceiling on a session that has found nothing at all. Nothing is known to
// wedge a sweep, but a scanner that quietly stopped answering would
// otherwise sit there forever looking exactly like an empty room. Set well
// above the time a full protocol sweep needs so a slow protocol at the end
// of the list is never cut off before it gets its turn.
#define NFC_SESSION_MAX_MS 3000

#define NFC_LOG_INTERVAL_MS 1000

// Card mode. EFD is a hardware bit; polling it is cheap. 20ms keeps the
// latency well inside one 100ms Go tick while leaving the CPU mostly idle.
#define NFC_FIELD_POLL_INTERVAL_MS 20

// Card mode latch, asymmetric on purpose - see the big comment above.
#define NFC_FIELD_MIN_PULSE_MS 20
#define NFC_FIELD_HOLDOFF_MS 750

// Card mode worker stack. Only ever does furi_hal_nfc calls and integer
// arithmetic - no storage, no formatting.
#define NFC_FIELD_WORKER_STACK 2048

struct NfcScan {
    Nfc* nfc; // Card mode only
    NfcScanner* scanner; // Card mode
    FuriThread* worker; // Reader mode - polls the external field detector
    NfcScanMode mode;

    volatile bool worker_running; // Reader mode: tells the worker to wind up
    volatile bool hal_ok; // Reader mode: did furi_hal_nfc_acquire() succeed

    volatile uint32_t last_hit_tick;

    // Diagnostics, incremented on a worker thread, read/logged on the GUI
    // thread. Torn reads cost at most an off-by-one in a counter.
    volatile uint32_t detections; // card: scanner hits / reader: field latches
    volatile uint32_t raw_edges; // reader mode: undebounced EFD transitions
    volatile bool raw_field; // reader mode: undebounced EFD bit right now
    volatile uint32_t last_protocol; // card mode: first protocol detected

    // Card mode. session_hit is set by the scanner callback and cleared by
    // the GUI thread when it retires the session, so a detection only ever
    // counts for the sweep that actually produced it.
    volatile bool session_hit;
    uint32_t session_start_tick;
    uint32_t sessions; // how many checks we've run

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
    scan->session_hit = true;
    if(event.data.protocol_num > 0 && event.data.protocols) {
        scan->last_protocol = (uint32_t)event.data.protocols[0];
    }
}

// Reader mode. Fully passive: acquires the HAL, arms the external field
// detector, and polls it. Nothing is ever transmitted.
static int32_t nfc_scan_field_worker(void* context) {
    NfcScan* scan = context;

    // Surface a dead/busy radio rather than failing silently - a HAL we
    // never got hold of and a room with no readers in it look identical
    // from the Go screen otherwise. nfc_scan_is_running() reports this back
    // so the reading shows "--" instead of a permanent, plausible 0%.
    if(furi_hal_nfc_acquire() != FuriHalNfcErrorNone) {
        scan->hal_ok = false;
        return -1;
    }
    scan->hal_ok = true;

    furi_hal_nfc_low_power_mode_stop();
    furi_hal_nfc_field_detect_start();

    bool raw_last = false;
    uint32_t raw_since = furi_get_tick();
    bool latched = false;
    uint32_t last_seen = 0;

    while(scan->worker_running) {
        bool raw = furi_hal_nfc_field_is_present();
        uint32_t now = furi_get_tick();

        if(raw) last_seen = now;

        if(raw != raw_last) {
            raw_last = raw;
            raw_since = now;
            scan->raw_field = raw;
            scan->raw_edges++;
        }

        if(!latched) {
            if(raw && (now - raw_since) >= furi_ms_to_ticks(NFC_FIELD_MIN_PULSE_MS)) {
                latched = true;
                scan->detections++;
            }
        } else if(!raw && (now - last_seen) >= furi_ms_to_ticks(NFC_FIELD_HOLDOFF_MS)) {
            latched = false;
        }

        // Keep the freshness score pinned for as long as the latch holds,
        // gaps in the burst train included. Because this runs while still
        // latched, the moment the latch drops last_hit_tick is one poll
        // interval old, so the score decays from a full 100 rather than
        // stepping down by however long the hold-off was.
        if(latched) scan->last_hit_tick = now;

        furi_delay_ms(NFC_FIELD_POLL_INTERVAL_MS);
    }

    // Leave the radio quiet - never exit with the front end powered up.
    furi_hal_nfc_field_detect_stop();
    furi_hal_nfc_low_power_mode_start();
    furi_hal_nfc_release();

    return 0;
}

NfcScan* nfc_scan_alloc(void) {
    NfcScan* scan = malloc(sizeof(NfcScan));
    scan->nfc = NULL;
    scan->scanner = NULL;
    scan->worker = NULL;
    scan->mode = NfcScanModeCard; // placeholder; nfc_scan_start() sets the real one
    scan->worker_running = false;
    scan->hal_ok = false;
    scan->last_hit_tick = 0;
    scan->detections = 0;
    scan->raw_edges = 0;
    scan->raw_field = false;
    scan->last_protocol = 0;
    scan->session_hit = false;
    scan->session_start_tick = 0;
    scan->sessions = 0;
    scan->last_log_tick = 0;
    scan->running = false;
    return scan;
}

void nfc_scan_free(NfcScan* scan) {
    nfc_scan_stop(scan);
    free(scan);
}

void nfc_scan_start(NfcScan* scan, NfcScanMode mode) {
    applog("nfc_scan_start: mode=%d", mode);
    scan->last_hit_tick = 0;
    scan->detections = 0;
    scan->raw_edges = 0;
    scan->raw_field = false;
    scan->last_protocol = 0;
    scan->session_hit = false;
    scan->sessions = 0;
    scan->last_log_tick = 0;
    scan->mode = mode;

    if(mode == NfcScanModeCard) {
        // nfc_alloc() takes the exclusive furi_hal_nfc lock on the calling
        // thread, and nfc_free() must release it from that same thread -
        // hence allocating here and freeing in nfc_scan_stop() rather than
        // holding it for the app's whole lifetime. Reader mode deliberately
        // never allocates one: its worker takes that lock itself.
        applog("nfc_scan_start: calling nfc_alloc()");
        scan->nfc = nfc_alloc();
        applog("nfc_scan_start: nfc_alloc() returned %s", scan->nfc ? "non-null" : "NULL");
        if(!scan->nfc) return;

        applog("nfc_scan_start: calling nfc_scanner_alloc");
        scan->scanner = nfc_scanner_alloc(scan->nfc);
        applog(
            "nfc_scan_start: nfc_scanner_alloc returned %s", scan->scanner ? "non-null" : "NULL");
        if(!scan->scanner) {
            nfc_free(scan->nfc);
            scan->nfc = NULL;
            return;
        }

        scan->session_start_tick = furi_get_tick();
        nfc_scanner_start(scan->scanner, nfc_scan_scanner_cb, scan);
        applog("nfc_scan_start: nfc_scanner_start returned");
    } else {
        // hal_ok starts true so the reading is valid from the first tick;
        // the worker only ever clears it, and it does so before it can
        // possibly have reported a detection.
        scan->hal_ok = true;
        scan->worker_running = true;
        scan->worker = furi_thread_alloc_ex(
            "HotColdNfcField", NFC_FIELD_WORKER_STACK, nfc_scan_field_worker, scan);
        furi_thread_start(scan->worker);
        applog("nfc_scan_start: field detect worker started");
    }

    scan->running = true;
}

void nfc_scan_stop(NfcScan* scan) {
    // Not gated on `running`: a start() that bailed halfway leaves an Nfc
    // instance holding the HAL lock, and that has to come back either way.
    if(!scan->running && !scan->nfc && !scan->worker) return;

    applog(
        "nfc_scan_stop: mode=%d detections=%lu raw_edges=%lu sessions=%lu",
        scan->mode,
        (unsigned long)scan->detections,
        (unsigned long)scan->raw_edges,
        (unsigned long)scan->sessions);

    if(scan->worker) {
        scan->worker_running = false;
        furi_thread_join(scan->worker);
        furi_thread_free(scan->worker);
        scan->worker = NULL;
    }
    if(scan->scanner) {
        nfc_scanner_stop(scan->scanner);
        nfc_scanner_free(scan->scanner);
        scan->scanner = NULL;
    }
    if(scan->nfc) {
        nfc_free(scan->nfc);
        scan->nfc = NULL;
    }

    scan->running = false;
}

bool nfc_scan_is_running(NfcScan* scan) {
    if(!scan->running) return false;
    // Reader mode: the worker may have given up on a busy radio after
    // start() already returned successfully.
    if(scan->mode == NfcScanModeReader) return scan->hal_ok;
    return scan->scanner != NULL;
}

// Card mode only. NfcScanner reports a detection and then considers its job
// done, so each sweep is one self-contained "check" and we retire it once
// it has answered.
//
// The retirement is a full free/alloc rather than a stop/start on the same
// instance, and that is what stops a card reading as present forever after
// it has been taken away: a reused scanner can carry its previous session's
// result into the next one, so a single genuine detection kept re-arriving
// and pinned the score at 100 for the rest of the session - indistinguishable
// from the Flipper detecting its own field. A brand new scanner has nothing
// to carry over, so every reading on screen has to be re-earned by a sweep
// that just found something. If the card is gone, the fresh sweep reports
// nothing, and the score decays to zero on its own.
//
// Called from nfc_scan_poll_score() - i.e. the GUI thread - deliberately,
// never from the scanner callback: nfc_scanner_stop() joins the scanner's
// own worker thread, so calling it from inside that thread's callback
// would deadlock.
static void nfc_scan_restart_session_if_due(NfcScan* scan) {
    if(!scan->running || scan->mode != NfcScanModeCard || !scan->scanner) return;

    uint32_t session_ms = nfc_elapsed_ms_since(scan->session_start_tick);
    // A session that has answered is spent, but don't churn faster than the
    // floor. One that hasn't answered is still usefully sweeping protocols -
    // leave it alone until the ceiling, since restarting sends it back to
    // the start of that sweep and it might not yet have reached the protocol
    // the card in front of it actually speaks.
    bool answered = scan->session_hit && session_ms >= NFC_SESSION_MIN_MS;
    bool stalled = session_ms >= NFC_SESSION_MAX_MS;
    if(!answered && !stalled) return;

    nfc_scanner_stop(scan->scanner);
    nfc_scanner_free(scan->scanner);

    // Cleared only now that the old scanner's thread is joined, so a
    // detection from the outgoing session can't leak into the new one.
    scan->session_hit = false;
    scan->session_start_tick = furi_get_tick();
    scan->sessions++;

    scan->scanner = nfc_scanner_alloc(scan->nfc);
    if(!scan->scanner) {
        // Nothing left to poll; nfc_scan_is_running() reports this so the
        // Go screen shows "--" rather than a stuck 0%.
        applog("nfc_scan: nfc_scanner_alloc returned NULL on session %lu", (unsigned long)scan->sessions);
        return;
    }
    nfc_scanner_start(scan->scanner, nfc_scan_scanner_cb, scan);
}

static void nfc_scan_log_if_due(NfcScan* scan) {
    if(scan->last_log_tick != 0 && nfc_elapsed_ms_since(scan->last_log_tick) < NFC_LOG_INTERVAL_MS)
        return;
    scan->last_log_tick = furi_get_tick();

    applog(
        "nfc poll: mode=%d detections=%lu age=%lums raw_field=%d raw_edges=%lu sessions=%lu "
        "session_hit=%d last_proto=%lu hal_ok=%d",
        scan->mode,
        (unsigned long)scan->detections,
        (unsigned long)(scan->last_hit_tick ? nfc_elapsed_ms_since(scan->last_hit_tick) : 0),
        scan->raw_field,
        (unsigned long)scan->raw_edges,
        (unsigned long)scan->sessions,
        scan->session_hit,
        (unsigned long)scan->last_protocol,
        scan->hal_ok);
}

uint8_t nfc_scan_poll_score(NfcScan* scan) {
    if(!scan->running) return 0;

    nfc_scan_restart_session_if_due(scan);
    nfc_scan_log_if_due(scan);

    if(scan->last_hit_tick == 0) return 0;

    uint32_t elapsed_ms = nfc_elapsed_ms_since(scan->last_hit_tick);
    if(elapsed_ms >= NFC_SCORE_DECAY_MS) return 0;

    return (uint8_t)(100 - (elapsed_ms * 100 / NFC_SCORE_DECAY_MS));
}
