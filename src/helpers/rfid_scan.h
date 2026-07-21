#pragma once

#include <furi.h>
#include <stdint.h>

// 125kHz LF RFID is short range and effectively binary - either a badge is
// close enough to disturb the reader's field or it isn't. Same decay-score
// trick as helpers/infrared_scan.h: bump to 100 whenever the reader senses
// a tag, decay to 0 over ~2s of silence.
typedef struct RfidScan RfidScan;

RfidScan* rfid_scan_alloc(void);
void rfid_scan_free(RfidScan* scan);

void rfid_scan_start(RfidScan* scan);
void rfid_scan_stop(RfidScan* scan);

// Call periodically (e.g. every 100ms).
uint8_t rfid_scan_poll_score(RfidScan* scan);
