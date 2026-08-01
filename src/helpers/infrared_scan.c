#include "infrared_scan.h"
#include "applog.h"
#include <furi_hal_infrared.h>
#include <infrared.h>
#include <stdlib.h>
#include <string.h>

// This used to sit on top of `infrared_worker` and score purely on
// recency: any received signal set the score to 100 and it decayed to 0
// over two seconds. That is a "something just happened" light, not a
// meter - it read 0 until an emitter fired and then slammed straight to
// the top, with nothing in between and no relation to how close you were.
//
// The worker is also the wrong layer for this. It only hands a signal up
// once decoding completes or after a 150ms silence timeout, and it caps a
// burst at MAX_TIMINGS_AMOUNT timings - so a *held* remote (gaps well
// under 150ms) accumulates into one giant raw signal and reports almost
// nothing while it's being held, which is exactly when you're hunting.
//
// So we drive the IR RX capture directly instead. The HAL hands us every
// edge with its duration in microseconds; we queue those from the ISR,
// drain them on each poll, and measure the two things that actually track
// distance on a demodulating receiver (see infrared_scan.h). Decoding for
// IrModeData is done here too, with the same infrared_decode() state
// machine the worker uses internally - just fed from our own drain loop.

// Matches the stock worker's burst boundary. Only used to flush the
// decoder at the end of a transmission, so the last frame of a press
// isn't stuck waiting for an edge that won't come until the next press.
#define IR_RX_SILENCE_TIMEOUT_US 150000

// One NEC frame is ~68 edges; a 100ms poll interval sees at most a couple
// of frames plus noise. 512 slots is ~4KB of heap and leaves a wide margin
// for a poll that runs late.
#define IR_TIMING_QUEUE_LEN 512

// Sentinel duration pushed by the silence-timeout ISR. Real captures are
// never 0us long.
#define IR_TIMING_SILENCE 0

// Per-poll EMA weights, in percent of the gap to the new target. Rising
// fast keeps the meter responsive when you swing towards an emitter;
// falling slower (~2s to empty) stops it strobing in the gaps between
// frames, which are as long as the frames themselves.
#define IR_EMA_ATTACK_PCT 50
#define IR_EMA_RELEASE_PCT 12

// Don't let one absurd capture (a steady IR source that pins the
// receiver's output low across several polls) count as more carrier than
// the poll window actually contained.
#define IR_DUTY_PPM_MAX 1000000

#define IR_LOG_INTERVAL_MS 1000

typedef struct {
    uint32_t duration; // microseconds, or IR_TIMING_SILENCE
    bool level; // true = mark (carrier present) for that duration
} IrTiming;

// Piecewise-linear breakpoints, spaced roughly logarithmically: most of
// the interesting range lives in the bottom decade, where a fading emitter
// actually is, and a strong one still has somewhere to climb.
typedef struct {
    uint32_t x;
    uint8_t y;
} IrCurvePoint;

// Carrier duty in ppm -> score. A cleanly received held remote runs around
// 20-25% duty (NEC: ~27ms of mark per 108ms frame period), so ~200000ppm
// is "right on top of it" and the fade-out below a few percent is where
// the curve spends its resolution.
static const IrCurvePoint ir_duty_curve[] = {
    {0, 0},
    {100, 8},
    {1000, 25},
    {5000, 40},
    {20000, 58},
    {60000, 75},
    {150000, 90},
    {300000, 100},
};

// Decoded frames per second, x10 -> score. A held remote repeats at ~9-10
// frames/s when every frame lands; losing frames to distance drags the
// rate down long before reception stops entirely.
static const IrCurvePoint ir_frame_rate_curve[] = {
    {0, 0},
    {5, 20},
    {10, 32},
    {30, 50},
    {60, 68},
    {100, 85},
    {150, 100},
};

struct InfraredScan {
    IrMode mode;
    bool running;

    FuriStreamBuffer* timings; // ISR -> poll, IrTiming records
    InfraredDecoderHandler* decoder;

    volatile uint32_t overruns; // timings dropped because the queue was full

    uint32_t last_poll_tick;
    int32_t score_x100; // smoothed meter, 0-10000
    uint32_t last_log_tick;
};

static uint32_t ticks_to_ms(uint32_t ticks) {
    return (uint32_t)(((uint64_t)ticks * 1000) / furi_kernel_get_tick_frequency());
}

static uint8_t ir_curve_lookup(const IrCurvePoint* points, size_t count, uint32_t x) {
    if(x <= points[0].x) return points[0].y;
    for(size_t i = 1; i < count; i++) {
        if(x > points[i].x) continue;
        uint32_t span = points[i].x - points[i - 1].x;
        uint32_t into = x - points[i - 1].x;
        uint32_t rise = (uint32_t)(points[i].y - points[i - 1].y);
        return (uint8_t)(points[i - 1].y + (rise * into / span));
    }
    return points[count - 1].y;
}

static void infrared_scan_capture_isr(void* context, bool level, uint32_t duration) {
    InfraredScan* scan = context;
    // A capture reports the level that just *ended* and how long it lasted.
    IrTiming timing = {.duration = duration ? duration : 1, .level = level};
    if(furi_stream_buffer_send(scan->timings, &timing, sizeof(timing), 0) != sizeof(timing)) {
        scan->overruns++;
    }
}

static void infrared_scan_timeout_isr(void* context) {
    InfraredScan* scan = context;
    IrTiming timing = {.duration = IR_TIMING_SILENCE, .level = false};
    if(furi_stream_buffer_send(scan->timings, &timing, sizeof(timing), 0) != sizeof(timing)) {
        scan->overruns++;
    }
}

InfraredScan* infrared_scan_alloc(void) {
    InfraredScan* scan = malloc(sizeof(InfraredScan));
    memset(scan, 0, sizeof(InfraredScan));
    scan->mode = IrModeAll;
    scan->timings =
        furi_stream_buffer_alloc(sizeof(IrTiming) * IR_TIMING_QUEUE_LEN, sizeof(IrTiming));
    scan->decoder = infrared_alloc_decoder();
    return scan;
}

void infrared_scan_free(InfraredScan* scan) {
    if(scan->running) infrared_scan_stop(scan);
    infrared_free_decoder(scan->decoder);
    furi_stream_buffer_free(scan->timings);
    free(scan);
}

void infrared_scan_start(InfraredScan* scan, IrMode mode) {
    scan->mode = mode;
    scan->overruns = 0;
    scan->score_x100 = 0;
    scan->last_poll_tick = furi_get_tick();
    scan->last_log_tick = scan->last_poll_tick;
    furi_stream_buffer_reset(scan->timings);
    infrared_reset_decoder(scan->decoder);

    // furi_hal_infrared_async_rx_start() furi_check()s that the peripheral
    // is idle - another app or a stray TX would abort us outright, so ask
    // first and stay stopped rather than crashing the Go screen.
    if(furi_hal_infrared_is_busy()) {
        applog("infrared_scan_start: IR peripheral busy, not starting");
        return;
    }

    applog("infrared_scan_start: mode=%d", mode);
    furi_hal_infrared_async_rx_set_capture_isr_callback(infrared_scan_capture_isr, scan);
    furi_hal_infrared_async_rx_set_timeout_isr_callback(infrared_scan_timeout_isr, scan);
    furi_hal_infrared_async_rx_start();
    // Timeout is armed after the RX timer is up, same order as the stock
    // worker - it programs a compare channel on the running timer.
    furi_hal_infrared_async_rx_set_timeout(IR_RX_SILENCE_TIMEOUT_US);
    scan->running = true;
}

void infrared_scan_stop(InfraredScan* scan) {
    if(!scan->running) return;
    applog("infrared_scan_stop: overruns=%lu", (unsigned long)scan->overruns);
    furi_hal_infrared_async_rx_set_timeout_isr_callback(NULL, NULL);
    furi_hal_infrared_async_rx_set_capture_isr_callback(NULL, NULL);
    furi_hal_infrared_async_rx_stop();
    scan->running = false;
}

bool infrared_scan_is_running(InfraredScan* scan) {
    return scan->running;
}

uint8_t infrared_scan_poll_score(InfraredScan* scan) {
    if(!scan->running) return 0;

    uint32_t now = furi_get_tick();
    uint32_t dt_ms = ticks_to_ms(now - scan->last_poll_tick);
    // Two polls inside the same millisecond would divide by zero below;
    // the queue keeps its contents for the next call either way.
    if(dt_ms == 0) return (uint8_t)((scan->score_x100 + 50) / 100);
    scan->last_poll_tick = now;

    uint32_t mark_us = 0;
    uint32_t frames = 0;

    IrTiming timing;
    while(furi_stream_buffer_receive(scan->timings, &timing, sizeof(timing), 0) ==
          sizeof(timing)) {
        if(timing.duration == IR_TIMING_SILENCE) {
            // End of transmission: some protocols only become decodable
            // once the trailing space is known to be over.
            if(infrared_check_decoder_ready(scan->decoder)) frames++;
            continue;
        }
        if(timing.level) mark_us += timing.duration;
        if(infrared_decode(scan->decoder, timing.level, timing.duration)) frames++;
    }

    // A mark that straddles polls is only reported when it ends, so its
    // whole duration lands in one window and can overshoot it.
    uint32_t duty_ppm = (uint32_t)((uint64_t)mark_us * 1000 / dt_ms);
    if(duty_ppm > IR_DUTY_PPM_MAX) duty_ppm = IR_DUTY_PPM_MAX;
    uint32_t frame_rate_x10 = (uint32_t)((uint64_t)frames * 10000 / dt_ms);

    uint8_t target = (scan->mode == IrModeData) ?
                         ir_curve_lookup(
                             ir_frame_rate_curve,
                             COUNT_OF(ir_frame_rate_curve),
                             frame_rate_x10) :
                         ir_curve_lookup(ir_duty_curve, COUNT_OF(ir_duty_curve), duty_ppm);

    int32_t target_x100 = (int32_t)target * 100;
    int32_t delta = target_x100 - scan->score_x100;
    int32_t weight = (delta > 0) ? IR_EMA_ATTACK_PCT : IR_EMA_RELEASE_PCT;
    scan->score_x100 += delta * weight / 100;
    // Integer division truncates towards zero, so a small remaining gap
    // would otherwise stall forever a point or two off the target.
    if(delta != 0 && scan->score_x100 != target_x100 &&
       ((delta > 0) ? (scan->score_x100 >= target_x100 - 1) :
                      (scan->score_x100 <= target_x100 + 1))) {
        scan->score_x100 = target_x100;
    }
    if(scan->score_x100 < 0) scan->score_x100 = 0;
    if(scan->score_x100 > 10000) scan->score_x100 = 10000;

    if(ticks_to_ms(now - scan->last_log_tick) >= IR_LOG_INTERVAL_MS) {
        scan->last_log_tick = now;
        if(duty_ppm || frames || scan->score_x100) {
            applog(
                "ir poll: mode=%d duty=%luppm frames=%lu rate=%lu.%lu/s target=%u score=%ld "
                "overruns=%lu",
                scan->mode,
                (unsigned long)duty_ppm,
                (unsigned long)frames,
                (unsigned long)(frame_rate_x10 / 10),
                (unsigned long)(frame_rate_x10 % 10),
                target,
                (long)(scan->score_x100 / 100),
                (unsigned long)scan->overruns);
        }
    }

    return (uint8_t)((scan->score_x100 + 50) / 100);
}
