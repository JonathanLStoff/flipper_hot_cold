#include "esp32_uart.h"
#include "applog.h"
#include <furi_hal_serial.h>
#include <furi_hal_serial_control.h>
#include <stdlib.h>
#include <string.h>

// ISR -> FuriStreamBuffer -> worker thread, same pattern as Flipper's own
// `example_uart_echo`: the async RX callback only ever pushes raw bytes
// into a stream buffer; all Marauder-protocol parsing happens on a normal
// -priority worker thread.

#define TAG "Esp32Uart"
#define RX_STREAM_BUFFER_SIZE 2048
#define LINE_BUFFER_SIZE 160

typedef enum {
    Esp32ModeIdle,
    Esp32ModeWifiDiscovery,
    Esp32ModeWifiTrackAp,
} Esp32Mode;

struct Esp32Uart {
    FuriHalSerialHandle* serial_handle;
    FuriStreamBuffer* rx_stream;
    FuriThread* worker_thread;
    volatile bool running;

    char line_buf[LINE_BUFFER_SIZE];
    size_t line_len;

    Esp32DeviceCallback device_cb;
    void* device_cb_context;
    Esp32RssiCallback rssi_cb;
    void* rssi_cb_context;

    Esp32Mode mode;
    int track_ap_index; // which `list -a` index we're tracking, while mode == Esp32ModeWifiTrackAp
    char track_ap_essid[33]; // same AP's SSID - matches the live fox-hunt RSSI stream (see parse_foxhunt_rssi_line)
    Esp32TrackStats track_stats; // written on the worker thread, read by the Go screen

    // `list -c` context: which AP group the station lines we're currently
    // parsing belong to - reset at the top of every `list -c` dump by the
    // first group-header line we see.
    char client_ctx_essid[33];
    int8_t client_ctx_rssi;

    volatile bool channel_reply_received;
};

static void esp32_uart_on_irq(FuriHalSerialHandle* handle, FuriHalSerialRxEvent event, void* context) {
    Esp32Uart* uart = context;
    if(event & FuriHalSerialRxEventData) {
        uint8_t data = furi_hal_serial_async_rx(handle);
        furi_stream_buffer_send(uart->rx_stream, &data, 1, 0);
    }
}

static bool is_all_digits(const char* s) {
    if(*s == '\0') return false;
    for(const char* p = s; *p != '\0'; p++) {
        if(*p < '0' || *p > '9') return false;
    }
    return true;
}

static bool looks_like_mac(const char* s) {
    if(strlen(s) != 17) return false;
    for(int i = 0; i < 17; i++) {
        char c = s[i];
        if((i % 3) == 2) {
            if(c != ':') return false;
        } else if(!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f'))) {
            return false;
        }
    }
    return true;
}

typedef struct {
    int index;
    uint8_t channel;
    char essid[33];
    int8_t rssi;
    bool selected;
} ApRow;

// Parses Marauder's `list -a` row format:
//   [<idx>][CH:<ch>] <essid> <rssi>
//   [<idx>][CH:<ch>] <essid> <rssi> (selected)
// The essid itself may contain spaces, so we find the *last* space to
// split the trailing rssi off instead of naive whitespace tokenizing.
static bool parse_ap_row(const char* line, ApRow* out) {
    if(line[0] != '[') return false;
    const char* p = line + 1;
    char* end;

    long idx = strtol(p, &end, 10);
    if(end == p || *end != ']') return false;
    p = end + 1;

    if(strncmp(p, "[CH:", 4) != 0) return false;
    p += 4;
    long ch = strtol(p, &end, 10);
    if(end == p || *end != ']') return false;
    p = end + 1;

    if(*p != ' ') return false;
    p += 1;

    char rest[64];
    strlcpy(rest, p, sizeof(rest));

    bool selected = false;
    char* sel = strstr(rest, " (selected)");
    if(sel) {
        selected = true;
        *sel = '\0';
    }

    char* last_space = strrchr(rest, ' ');
    if(!last_space) return false;
    *last_space = '\0';
    char* rssi_str = last_space + 1;

    char* rssi_end;
    long rssi = strtol(rssi_str, &rssi_end, 10);
    if(rssi_end == rssi_str || *rssi_end != '\0') return false;

    out->index = (int)idx;
    out->channel = (uint8_t)ch;
    strlcpy(out->essid, rest, sizeof(out->essid));
    out->rssi = (int8_t)rssi;
    out->selected = selected;
    return true;
}

// Parses Marauder's `list -c` AP-group header format: "[<idx>] <essid> <rssi>:"
// (note: no "[CH:" - that's what tells it apart from an AP row above -
// and a trailing colon instead of an optional " (selected)").
static bool parse_client_group_header(const char* line, char* essid_out, size_t essid_out_size, int8_t* rssi_out) {
    if(line[0] != '[') return false;
    const char* p = line + 1;
    char* end;

    strtol(p, &end, 10); // AP index - we don't need it, just validating the shape
    if(end == p || *end != ']') return false;
    p = end + 1;

    if(*p != ' ') return false; // list -a would have "[CH:" here instead
    p += 1;

    size_t len = strlen(p);
    if(len == 0 || p[len - 1] != ':') return false;

    char rest[64];
    strlcpy(rest, p, sizeof(rest));
    size_t rest_len = strlen(rest);
    if(rest_len > 0) rest[rest_len - 1] = '\0'; // drop trailing ':'

    char* last_space = strrchr(rest, ' ');
    if(!last_space) return false;
    *last_space = '\0';
    char* rssi_str = last_space + 1;

    char* rssi_end;
    long rssi = strtol(rssi_str, &rssi_end, 10);
    if(rssi_end == rssi_str || *rssi_end != '\0') return false;

    strlcpy(essid_out, rest, essid_out_size);
    *rssi_out = (int8_t)rssi;
    return true;
}

// Parses Marauder's `list -c` station row format: "  [<idx>] <mac>" (+ " (selected)").
// No RSSI here - Marauder just never prints one for stations.
static bool parse_client_station_row(const char* line, char* mac_out, size_t mac_out_size) {
    if(line[0] != ' ' || line[1] != ' ' || line[2] != '[') return false;
    const char* p = line + 3;
    char* end;

    strtol(p, &end, 10); // station index - not needed, we match by MAC
    if(end == p || *end != ']') return false;
    p = end + 1;

    if(*p != ' ') return false;
    p += 1;

    char rest[40];
    strlcpy(rest, p, sizeof(rest));
    char* sel = strstr(rest, " (selected)");
    if(sel) *sel = '\0';

    if(!looks_like_mac(rest)) return false;
    strlcpy(mac_out, rest, mac_out_size);
    return true;
}

// Parses Marauder's live fox-hunt RSSI-changed line: "<essid> RSSI: <rssi>"
// - printed by beaconSnifferCallback() (WiFiScan.cpp) only for the AP
// currently selected by `foxhunt -w`, only when a freshly captured beacon
// changes its RSSI by more than +-1dBm. This is the *only* thing that
// keeps an AP's RSSI live during tracking - `list -a` during `scanall`
// discovery is a write-once snapshot from when the AP was first seen
// (apSnifferCallbackFull only sets .rssi when adding a brand new AP,
// never on a re-seen beacon), and that same static value is still what
// `list -a` echoes back afterward unless this live path has updated it.
static bool parse_foxhunt_rssi_line(const char* line, char* essid_out, size_t essid_out_size, int8_t* rssi_out) {
    const char* marker = strstr(line, " RSSI: ");
    if(!marker) return false;

    size_t essid_len = (size_t)(marker - line);
    if(essid_len >= essid_out_size) essid_len = essid_out_size - 1;
    memcpy(essid_out, line, essid_len);
    essid_out[essid_len] = '\0';

    const char* rssi_str = marker + strlen(" RSSI: ");
    char* end;
    long rssi = strtol(rssi_str, &end, 10);
    if(end == rssi_str) return false;

    *rssi_out = (int8_t)rssi;
    return true;
}

static void esp32_uart_handle_line(Esp32Uart* uart, char* line) {
    size_t len = strlen(line);
    if(len > 0 && line[len - 1] == '\r') line[--len] = '\0';

    // Marauder reprints a bare "> " prompt (no trailing newline of its
    // own) after every command - strip it if it's glued to the front of
    // whatever we just read. Don't touch other leading whitespace: a
    // `list -c` station row's exactly-two-space indentation ("  [<idx>]
    // <mac>") is how we tell it apart from other line shapes below.
    while(line[0] == '>' && line[1] == ' ') line += 2;
    if(line[0] == '\0') return;

    FURI_LOG_D(TAG, "RX: %s", line);

    if(is_all_digits(line)) {
        // Reply to our "channel" handshake command.
        uart->channel_reply_received = true;
        return;
    }

    // "list -c" station row - check before the generic '[' branch below,
    // since it starts with leading spaces rather than '[' directly.
    char mac[18];
    if(parse_client_station_row(line, mac, sizeof(mac))) {
        if(uart->mode == Esp32ModeWifiDiscovery && uart->device_cb) {
            Esp32Device dev = {0};
            dev.is_client = true;
            strlcpy(dev.mac, mac, sizeof(dev.mac));
            strlcpy(dev.name, uart->client_ctx_essid, sizeof(dev.name));
            dev.rssi = uart->client_ctx_rssi;
            uart->device_cb(&dev, uart->device_cb_context);
        }
        return;
    }

    if(line[0] == '[') {
        char essid[33];
        int8_t rssi;
        if(parse_client_group_header(line, essid, sizeof(essid), &rssi)) {
            strlcpy(uart->client_ctx_essid, essid, sizeof(uart->client_ctx_essid));
            uart->client_ctx_rssi = rssi;
            return;
        }

        ApRow row;
        if(!parse_ap_row(line, &row)) return;

        if(uart->mode == Esp32ModeWifiDiscovery) {
            if(uart->device_cb) {
                Esp32Device dev = {0};
                snprintf(dev.selector, sizeof(dev.selector), "%d", row.index);
                strlcpy(dev.name, row.essid, sizeof(dev.name));
                dev.rssi = row.rssi;
                dev.channel = row.channel;
                uart->device_cb(&dev, uart->device_cb_context);
            }
        } else if(uart->mode == Esp32ModeWifiTrackAp) {
            // Match by index directly rather than trusting Marauder's own
            // "(selected)" marker - `foxhunt -w` not managing to flip that
            // flag for whatever reason shouldn't stop us from reading the
            // RSSI it's still updating for that AP regardless of selection
            // state (selection is a display-only concept on Marauder's side).
            if(row.index == uart->track_ap_index) {
                uart->track_stats.list_rssi_rows++;
                if(uart->rssi_cb)
                    uart->rssi_cb(row.rssi, Esp32RssiSourceListSnapshot, uart->rssi_cb_context);
            }
        }
        return;
    }

    if(uart->mode == Esp32ModeWifiTrackAp) {
        char essid[33];
        int8_t rssi;
        // Everything below is counted rather than logged - see the comment
        // on Esp32TrackStats in esp32_uart.h for why writing to the SD card
        // from this thread is a bad idea. signal_source_poll() logs one
        // summary line per second built from these counters, which answers
        // the same question ("is the live stream arriving at all?") without
        // stalling the RX path we're measuring.
        if(parse_foxhunt_rssi_line(line, essid, sizeof(essid), &rssi)) {
            if(strcmp(essid, uart->track_ap_essid) == 0) {
                uart->track_stats.live_rssi_lines++;
                if(uart->rssi_cb) uart->rssi_cb(rssi, Esp32RssiSourceLive, uart->rssi_cb_context);
            } else {
                // Parsed as a live RSSI line, but for a different AP than
                // the one we're tracking - shouldn't normally happen (only
                // the `.selected` AP gets this printed), counted in case
                // the essid we stored doesn't actually match what Marauder
                // considers this AP's name.
                uart->track_stats.essid_mismatches++;
                strlcpy(
                    uart->track_stats.last_unparsed,
                    essid,
                    sizeof(uart->track_stats.last_unparsed));
            }
        } else {
            uart->track_stats.unparsed_lines++;
            strlcpy(uart->track_stats.last_unparsed, line, sizeof(uart->track_stats.last_unparsed));
        }
    }
}

static int32_t esp32_uart_worker(void* context) {
    Esp32Uart* uart = context;
    uint8_t byte;
    while(uart->running) {
        size_t received = furi_stream_buffer_receive(uart->rx_stream, &byte, 1, 100);
        if(received == 0) continue;

        if(byte == '\n') {
            uart->line_buf[uart->line_len] = '\0';
            esp32_uart_handle_line(uart, uart->line_buf);
            uart->line_len = 0;
        } else if(byte != '\r' || uart->line_len == 0) {
            if(uart->line_len < LINE_BUFFER_SIZE - 1) {
                uart->line_buf[uart->line_len++] = (char)byte;
            } else {
                uart->line_len = 0; // corrupt/garbage line - drop and resync
            }
        }
    }
    return 0;
}

Esp32Uart* esp32_uart_alloc(void) {
    Esp32Uart* uart = malloc(sizeof(Esp32Uart));
    memset(uart, 0, sizeof(Esp32Uart));

    uart->rx_stream = furi_stream_buffer_alloc(RX_STREAM_BUFFER_SIZE, 1);

    uart->serial_handle = furi_hal_serial_control_acquire(FuriHalSerialIdUsart);
    if(uart->serial_handle) {
        furi_hal_serial_init(uart->serial_handle, ESP32_UART_BAUD);
        furi_hal_serial_async_rx_start(uart->serial_handle, esp32_uart_on_irq, uart, false);
    } else {
        FURI_LOG_E(TAG, "USART already in use - can't talk to the ESP32 board");
        applog("esp32_uart: USART already in use, can't talk to the ESP32 board");
    }

    uart->running = true;
    // 1024 was already tight for line parsing alone; the device callback
    // this thread invokes (device_scan_esp32_cb -> format_display_name)
    // now also does a MAC vendor lookup (mac_vendor_lookup ->
    // find_line_start/read_line), which chains several hundred more bytes
    // of locals (line/vendor buffers) on top of that on the *same* stack -
    // deep enough to overflow 1024 and hard-fault the whole device.
    uart->worker_thread = furi_thread_alloc_ex("Esp32UartWorker", 4096, esp32_uart_worker, uart);
    furi_thread_start(uart->worker_thread);

    return uart;
}

void esp32_uart_free(Esp32Uart* uart) {
    furi_assert(uart);

    uart->running = false;
    furi_thread_join(uart->worker_thread);
    furi_thread_free(uart->worker_thread);

    if(uart->serial_handle) {
        furi_hal_serial_async_rx_stop(uart->serial_handle);
        furi_hal_serial_deinit(uart->serial_handle);
        furi_hal_serial_control_release(uart->serial_handle);
    }

    furi_stream_buffer_free(uart->rx_stream);
    free(uart);
}

void esp32_uart_set_device_callback(Esp32Uart* uart, Esp32DeviceCallback cb, void* context) {
    uart->device_cb = cb;
    uart->device_cb_context = context;
}

void esp32_uart_set_rssi_callback(Esp32Uart* uart, Esp32RssiCallback cb, void* context) {
    uart->rssi_cb = cb;
    uart->rssi_cb_context = context;
}

static void esp32_uart_write_line(Esp32Uart* uart, const char* line) {
    applog("esp32_uart TX: %s", line);
    if(!uart->serial_handle) return;
    furi_hal_serial_tx(uart->serial_handle, (const uint8_t*)line, strlen(line));
    furi_hal_serial_tx(uart->serial_handle, (const uint8_t*)"\n", 1);
    furi_hal_serial_tx_wait_complete(uart->serial_handle);
}

bool esp32_uart_ping(Esp32Uart* uart, uint32_t timeout_ms) {
    uart->channel_reply_received = false;
    esp32_uart_write_line(uart, "channel");

    uint32_t waited = 0;
    while(!uart->channel_reply_received && waited < timeout_ms) {
        furi_delay_ms(20);
        waited += 20;
    }
    applog("esp32_uart_ping: %s", uart->channel_reply_received ? "OK" : "TIMED OUT");
    return uart->channel_reply_received;
}

void esp32_uart_wifi_discovery_start(Esp32Uart* uart, int channel_hint) {
    applog("esp32_uart_wifi_discovery_start: channel_hint=%d", channel_hint);
    uart->mode = Esp32ModeWifiDiscovery;
    uart->client_ctx_essid[0] = '\0';
    uart->client_ctx_rssi = 0;
    if(channel_hint > 0) {
        char cmd[24];
        snprintf(cmd, sizeof(cmd), "channel -s %d", channel_hint);
        esp32_uart_write_line(uart, cmd);
    }
    esp32_uart_write_line(uart, "scanall");
}

void esp32_uart_wifi_discovery_poll(Esp32Uart* uart) {
    esp32_uart_write_line(uart, "list -a");
    esp32_uart_write_line(uart, "list -c");
}

void esp32_uart_wifi_track_ap_start(
    Esp32Uart* uart, const char* selector, const char* essid, uint8_t channel) {
    applog(
        "esp32_uart_wifi_track_ap_start: selector=%s essid=%s channel=%u", selector, essid, channel);
    uart->mode = Esp32ModeWifiTrackAp;
    uart->track_ap_index = atoi(selector);
    strlcpy(uart->track_ap_essid, essid, sizeof(uart->track_ap_essid));
    memset(&uart->track_stats, 0, sizeof(uart->track_stats));

    // `foxhunt -w` (Marauder's Signal Strength Scan command) silently
    // no-ops - doesn't even set .selected - if a scan is already running
    // (`if (!wifi_scan_obj.scanning())` gates the whole handler in
    // CommandLine.cpp). We should already be stopped by the time we get
    // here (DeviceScan's on_exit sends `stopscan`), but that's a "should"
    // relying on scene-lifecycle timing on the Flipper side lining up with
    // the ESP32 having actually processed it - send it again explicitly,
    // right before, so there's no possible race where foxhunt's own
    // .selected-setting loop never ran at all.
    esp32_uart_write_line(uart, "stopscan");

    // Lock the channel ourselves rather than trusting foxhunt's own lock,
    // which only runs inside `#ifdef HAS_SCREEN` code on the ESP32 side -
    // see the big comment at the top of esp32_uart.h.
    if(channel > 0) {
        char cmd[24];
        snprintf(cmd, sizeof(cmd), "channel -s %u", channel);
        esp32_uart_write_line(uart, cmd);
    }

    // `foxhunt -w <idx>` sets .selected on every AP itself
    // (access_point.selected = (i == targ_index) for all of them), so a
    // preceding `select -a <idx>` isn't needed - and would actively be
    // wrong to send, since `select -a` *toggles* rather than sets.
    char cmd[32];
    snprintf(cmd, sizeof(cmd), "foxhunt -w %s", selector);
    esp32_uart_write_line(uart, cmd);
}

void esp32_uart_wifi_track_poll(Esp32Uart* uart) {
    // Deliberately not applog()'d: this now goes out once a second for as
    // long as the Go screen is up, and a TX line per second is exactly the
    // kind of steady SD-card churn that made the log unreadable before.
    if(!uart->serial_handle) return;
    furi_hal_serial_tx(uart->serial_handle, (const uint8_t*)"list -a\n", 8);
    furi_hal_serial_tx_wait_complete(uart->serial_handle);
}

void esp32_uart_get_track_stats(Esp32Uart* uart, Esp32TrackStats* out) {
    // Plain copy, no lock: the worker thread only ever increments these and
    // the reader only logs them, so a torn read costs at most one
    // off-by-one in a diagnostic counter.
    *out = uart->track_stats;
}

void esp32_uart_stop(Esp32Uart* uart) {
    applog("esp32_uart_stop");
    uart->mode = Esp32ModeIdle;
    esp32_uart_write_line(uart, "stopscan");
}
