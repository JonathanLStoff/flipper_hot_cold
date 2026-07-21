#include "rfid_scan.h"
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

#define RFID_SCORE_DECAY_MS 2000

struct RfidScan {
    ProtocolDict* dict;
    LFRFIDWorker* worker;
    volatile uint32_t last_hit_tick;
    bool running;
};

static void rfid_scan_cb(LFRFIDWorkerReadResult result, ProtocolId proto, void* context) {
    UNUSED(proto);
    RfidScan* scan = context;
    switch(result) {
    case LFRFIDWorkerReadSenseStart:
    case LFRFIDWorkerReadSenseEnd:
    case LFRFIDWorkerReadSenseCardStart:
    case LFRFIDWorkerReadSenseCardEnd:
    case LFRFIDWorkerReadStartASK:
    case LFRFIDWorkerReadStartPSK:
    case LFRFIDWorkerReadDone:
        scan->last_hit_tick = furi_get_tick();
        break;
    }
}

RfidScan* rfid_scan_alloc(void) {
    RfidScan* scan = malloc(sizeof(RfidScan));
    scan->dict = protocol_dict_alloc(lfrfid_protocols, LFRFIDProtocolMax);
    scan->worker = lfrfid_worker_alloc(scan->dict);
    scan->last_hit_tick = 0;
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
    scan->last_hit_tick = 0;
    lfrfid_worker_start_thread(scan->worker);
    lfrfid_worker_read_start(scan->worker, LFRFIDWorkerReadTypeAuto, rfid_scan_cb, scan);
    scan->running = true;
}

void rfid_scan_stop(RfidScan* scan) {
    if(!scan->running) return;
    lfrfid_worker_stop(scan->worker);
    lfrfid_worker_stop_thread(scan->worker);
    scan->running = false;
}

uint8_t rfid_scan_poll_score(RfidScan* scan) {
    if(scan->last_hit_tick == 0) return 0;

    uint32_t elapsed_ms =
        (furi_get_tick() - scan->last_hit_tick) * 1000 / furi_kernel_get_tick_frequency();
    if(elapsed_ms >= RFID_SCORE_DECAY_MS) return 0;

    return (uint8_t)(100 - (elapsed_ms * 100 / RFID_SCORE_DECAY_MS));
}
