#include "rfid_scan.h"
#include "applog.h"
#include <lfrfid/lfrfid_worker.h>
#include <lfrfid/protocols/lfrfid_protocols.h>
#include <toolbox/protocols/protocol_dict.h>
#include <stdlib.h>

// `lfrfid_worker` is the internal engine behind the stock "125 kHz RFID"
// app's "Read" screen. It needs a ProtocolDict of every protocol it knows
// how to decode - `lfrfid_protocols`/`LFRFIDProtocolMax` (from
// lfrfid_protocols.h) is the same table the stock app uses, we're just
// not picking any one of them: any Sense/Start/Done event means the
// reader's coil detected *something* nearby, which is what we want for a
// proximity indicator, regardless of whether it goes on to decode.
//
// LFRFIDWorkerReadResult's meanings, verified directly against the real
// firmware source (lib/lfrfid/lfrfid_worker_modes.c,
// lfrfid_worker_read_internal()/lfrfid_worker_mode_read_process()) rather
// than guessed from the SDK header's bare enum names - the difference
// matters a lot here:
//
//   - StartASK/StartPSK fire *unconditionally* at the very top of every
//     single read attempt, before any capture happens at all - it's
//     purely "I just armed the RFID timer for ASK/PSK demodulation", not
//     a presence signal in any sense. In `LFRFIDWorkerReadTypeAuto` (what
//     we use), a fresh attempt restarts every ~2050ms whenever nothing's
//     found (LFRFID_WORKER_READ_SWITCH_TIME_MS), so this fires on a
//     steady ~2s heartbeat *forever*, tag or no tag. An earlier version
//     of this file scored these as the *strongest*, most-trusted signal -
//     backwards, and exactly why the reader looked like it was
//     "detecting itself" on a ~2s cycle: it was just watching its own
//     read-retry loop, never anything external. Not scored at all now.
//   - SenseStart/SenseEnd come from a duty-cycle heuristic
//     (pulse-width/total-width ratio) computed from *actually captured*
//     antenna pulses - real analog data, but still just "something's
//     modulating the field", cheap for noise to trip. Scored as a capped,
//     fast-decaying signal.
//   - SenseCardStart/SenseCardEnd fire when a protocol decoder actually
//     recognizes a partial pattern match - real protocol-level signal,
//     stronger evidence than the duty-cycle heuristic above.
//   - Done fires only after a match reads back identically enough times
//     to pass that protocol's validation count - the strongest possible
//     signal, a fully validated read.

#define RFID_SCORE_DECAY_MS 2000 // ReadDone
#define RFID_CARD_SCORE_CAP 80 // SenseCardStart/End
#define RFID_CARD_DECAY_MS 1500
#define RFID_SENSE_SCORE_CAP 35 // SenseStart/End
#define RFID_SENSE_DECAY_MS 800

struct RfidScan {
    ProtocolDict* dict;
    LFRFIDWorker* worker;
    volatile uint32_t last_hit_tick; // Done - a fully validated read
    volatile uint32_t last_card_tick; // SenseCardStart/End - a real protocol pattern matched
    volatile uint32_t last_sense_tick; // SenseStart/End - duty-cycle heuristic on real pulses
    bool running;
};

static void rfid_scan_cb(LFRFIDWorkerReadResult result, ProtocolId proto, void* context) {
    UNUSED(proto);
    RfidScan* scan = context;
    switch(result) {
    case LFRFIDWorkerReadStartASK:
    case LFRFIDWorkerReadStartPSK:
        // Fires unconditionally every ~2s read-retry cycle, tag or not -
        // see the big comment above. Deliberately not scored.
        break;
    case LFRFIDWorkerReadSenseStart:
    case LFRFIDWorkerReadSenseEnd:
        scan->last_sense_tick = furi_get_tick();
        applog("rfid_scan: sense event result=%d", result);
        break;
    case LFRFIDWorkerReadSenseCardStart:
    case LFRFIDWorkerReadSenseCardEnd:
        scan->last_card_tick = furi_get_tick();
        applog("rfid_scan: card-pattern event result=%d", result);
        break;
    case LFRFIDWorkerReadDone:
        scan->last_hit_tick = furi_get_tick();
        applog("rfid_scan: validated read done");
        break;
    }
}

RfidScan* rfid_scan_alloc(void) {
    RfidScan* scan = malloc(sizeof(RfidScan));
    scan->dict = protocol_dict_alloc(lfrfid_protocols, LFRFIDProtocolMax);
    scan->worker = lfrfid_worker_alloc(scan->dict);
    scan->last_hit_tick = 0;
    scan->last_card_tick = 0;
    scan->last_sense_tick = 0;
    scan->running = false;
    return scan;
}

void rfid_scan_free(RfidScan* scan) {
    if(scan->running) rfid_scan_stop(scan);
    lfrfid_worker_free(scan->worker);
    protocol_dict_free(scan->dict);
    free(scan);
}

void rfid_scan_start(RfidScan* scan) {
    applog("rfid_scan_start");
    scan->last_hit_tick = 0;
    scan->last_card_tick = 0;
    scan->last_sense_tick = 0;
    lfrfid_worker_start_thread(scan->worker);
    lfrfid_worker_read_start(scan->worker, LFRFIDWorkerReadTypeAuto, rfid_scan_cb, scan);
    scan->running = true;
}

void rfid_scan_stop(RfidScan* scan) {
    if(!scan->running) return;
    applog("rfid_scan_stop");
    lfrfid_worker_stop(scan->worker);
    lfrfid_worker_stop_thread(scan->worker);
    scan->running = false;
}

static uint8_t decay_score(uint32_t last_tick, uint32_t now, uint8_t cap, uint32_t decay_ms) {
    if(last_tick == 0) return 0;
    uint32_t elapsed_ms = (now - last_tick) * 1000 / furi_kernel_get_tick_frequency();
    if(elapsed_ms >= decay_ms) return 0;
    return (uint8_t)(cap - (elapsed_ms * cap / decay_ms));
}

uint8_t rfid_scan_poll_score(RfidScan* scan) {
    uint32_t now = furi_get_tick();
    uint8_t score = decay_score(scan->last_hit_tick, now, 100, RFID_SCORE_DECAY_MS);
    uint8_t card_score = decay_score(scan->last_card_tick, now, RFID_CARD_SCORE_CAP, RFID_CARD_DECAY_MS);
    uint8_t sense_score = decay_score(scan->last_sense_tick, now, RFID_SENSE_SCORE_CAP, RFID_SENSE_DECAY_MS);
    if(card_score > score) score = card_score;
    if(sense_score > score) score = sense_score;
    return score;
}
