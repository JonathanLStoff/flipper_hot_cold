#include "infrared_scan.h"
#include "applog.h"
#include <infrared_worker.h>
#include <stdlib.h>

// `infrared_worker` is the same internal API the stock IR app uses to
// receive signals. There's only one RX callback
// (`infrared_worker_rx_set_received_signal_callback`) - it fires for
// every raw signal regardless of mode, decoding just determines whether
// `infrared_worker_signal_is_decoded()` comes back true for it. So both
// IrModeAll and IrModeData share the same callback; IrModeData just
// additionally requires the signal to have decoded into a known protocol
// before it counts as a "hit".

#define IR_SCORE_DECAY_MS 2000 // score reaches 0 this long after the last hit

struct InfraredScan {
    InfraredWorker* worker;
    IrMode mode;
    volatile uint32_t last_hit_tick;
    bool running;
};

static void infrared_scan_signal_cb(void* context, InfraredWorkerSignal* received_signal) {
    InfraredScan* scan = context;
    if(scan->mode == IrModeAll || infrared_worker_signal_is_decoded(received_signal)) {
        scan->last_hit_tick = furi_get_tick();
    }
}

InfraredScan* infrared_scan_alloc(void) {
    InfraredScan* scan = malloc(sizeof(InfraredScan));
    scan->worker = infrared_worker_alloc();
    scan->mode = IrModeAll;
    scan->last_hit_tick = 0;
    scan->running = false;
    return scan;
}

void infrared_scan_free(InfraredScan* scan) {
    if(scan->running) infrared_scan_stop(scan);
    infrared_worker_free(scan->worker);
    free(scan);
}

void infrared_scan_start(InfraredScan* scan, IrMode mode) {
    applog("infrared_scan_start: mode=%d", mode);
    scan->mode = mode;
    scan->last_hit_tick = 0;

    // Decoding must be on either way so infrared_worker_signal_is_decoded()
    // is meaningful in Data mode; leaving it on in All mode is harmless,
    // we just ignore the decoded/raw distinction there.
    infrared_worker_rx_enable_signal_decoding(scan->worker, true);
    infrared_worker_rx_set_received_signal_callback(
        scan->worker, infrared_scan_signal_cb, scan);

    infrared_worker_rx_start(scan->worker);
    scan->running = true;
}

void infrared_scan_stop(InfraredScan* scan) {
    if(!scan->running) return;
    applog("infrared_scan_stop");
    infrared_worker_rx_stop(scan->worker);
    scan->running = false;
}

uint8_t infrared_scan_poll_score(InfraredScan* scan) {
    if(scan->last_hit_tick == 0) return 0;

    uint32_t elapsed_ms = (furi_get_tick() - scan->last_hit_tick) * 1000 / furi_kernel_get_tick_frequency();
    if(elapsed_ms >= IR_SCORE_DECAY_MS) return 0;

    return (uint8_t)(100 - (elapsed_ms * 100 / IR_SCORE_DECAY_MS));
}
