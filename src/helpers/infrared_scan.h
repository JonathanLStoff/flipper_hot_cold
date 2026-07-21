#pragma once

#include <furi.h>
#include <stdint.h>
#include "wireless_type.h"

// The Flipper's IR receiver has no RSSI - it either sees a pulse or it
// doesn't. To fit the hot/cold "big number" metaphor we track how
// recently something was seen and decay a 0-100 "freshness" score over
// ~2 seconds, so the number visibly climbs when you're near an emitter
// that's actively firing and falls when it goes quiet.
typedef struct InfraredScan InfraredScan;

InfraredScan* infrared_scan_alloc(void);
void infrared_scan_free(InfraredScan* scan);

// IrModeData  = only count fully decoded protocol messages (a real remote).
// IrModeAll   = count any raw IR activity at all, decoded or not.
void infrared_scan_start(InfraredScan* scan, IrMode mode);
void infrared_scan_stop(InfraredScan* scan);

// Call periodically (e.g. every 100ms).
uint8_t infrared_scan_poll_score(InfraredScan* scan);
