#pragma once

#include <furi.h>
#include <stdint.h>
#include "wireless_type.h"

// The Flipper's IR receiver is a demodulating TSOP-style part: its output
// is digital, so there is no amplitude/RSSI to read - physically we cannot
// produce a dBm-style strength number the way WiFi or Sub-GHz can.
//
// What *does* vary continuously with distance is how much of the emitter's
// carrier actually makes it through: right at the edge of range the
// receiver starts clipping bits and dropping whole frames, so both the
// fraction of time it sees carrier and the rate of intact frames fall off
// smoothly as you back away, and rise again as you close in. That is what
// this measures.
//
//   IrModeAll  - carrier duty: the share of the last moment spent
//                receiving IR, mapped over a log-ish curve so the meter
//                still moves at the faint end instead of pinning.
//   IrModeData - decoded frame rate: how many complete, protocol-valid
//                messages per second are landing. Corrupted or unknown
//                bursts count for nothing, by definition of the mode.
//
// Both feed the same smoothed 0-100 meter (fast to rise, slower to fall),
// so the reading sweeps rather than flipping between 0 and pegged.
typedef struct InfraredScan InfraredScan;

InfraredScan* infrared_scan_alloc(void);
void infrared_scan_free(InfraredScan* scan);

void infrared_scan_start(InfraredScan* scan, IrMode mode);
void infrared_scan_stop(InfraredScan* scan);

// False if the IR peripheral was busy when we tried to start, so the Go
// screen can show "--" instead of a permanent, meaningless 0.
bool infrared_scan_is_running(InfraredScan* scan);

// Call periodically (e.g. every 100ms). Drains everything the capture ISR
// has queued since the last call, so the cadence sets the meter's
// resolution - don't call it much slower than the ~2s smoothing window.
uint8_t infrared_scan_poll_score(InfraredScan* scan);
