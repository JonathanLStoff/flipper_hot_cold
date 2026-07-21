#include "esp32_uart.h"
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
    Esp32ModeWifiTrack,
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

static void esp32_uart_handle_line(Esp32Uart* uart, char* line) {
    size_t len = strlen(line);
    if(len > 0 && line[len - 1] == '\r') line[--len] = '\0';

    // Marauder reprints a bare "> " prompt (no trailing newline of its
    // own) after every command - strip it if it's glued to the front of
    // whatever we just read.
    while(line[0] == '>' && line[1] == ' ') line += 2;
    while(line[0] == ' ') line++;
    if(line[0] == '\0') return;

    FURI_LOG_D(TAG, "RX: %s", line);

    if(is_all_digits(line)) {
        // Reply to our "channel" handshake command.
        uart->channel_reply_received = true;
        return;
    }

    if(line[0] == '[') {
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
        } else if(uart->mode == Esp32ModeWifiTrack && row.selected) {
            if(uart->rssi_cb) uart->rssi_cb(row.rssi, uart->rssi_cb_context);
        }
        return;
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
    }

    uart->running = true;
    uart->worker_thread = furi_thread_alloc_ex("Esp32UartWorker", 1024, esp32_uart_worker, uart);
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
    return uart->channel_reply_received;
}

void esp32_uart_wifi_discovery_start(Esp32Uart* uart, int channel_hint) {
    uart->mode = Esp32ModeWifiDiscovery;
    if(channel_hint > 0) {
        char cmd[24];
        snprintf(cmd, sizeof(cmd), "channel -s %d", channel_hint);
        esp32_uart_write_line(uart, cmd);
    }
    esp32_uart_write_line(uart, "scanall");
}

void esp32_uart_wifi_discovery_poll(Esp32Uart* uart) {
    esp32_uart_write_line(uart, "list -a");
}

void esp32_uart_wifi_track_start(Esp32Uart* uart, const char* selector, int channel_hint) {
    UNUSED(channel_hint); // foxhunt locks to the AP's real channel itself
    uart->mode = Esp32ModeWifiTrack;

    // `foxhunt -w <idx>` sets .selected on every AP itself
    // (access_point.selected = (i == targ_index) for all of them), so a
    // preceding `select -a <idx>` isn't needed - and would actively be
    // wrong to send, since `select -a` *toggles* rather than sets: if a
    // previous tracking session already left this AP selected, re-sending
    // `select -a` here would deselect it a moment before foxhunt reselects
    // it, for no benefit and one more chance for the two commands to race.
    char cmd[32];
    snprintf(cmd, sizeof(cmd), "foxhunt -w %s", selector);
    esp32_uart_write_line(uart, cmd);
}

void esp32_uart_wifi_track_poll(Esp32Uart* uart) {
    esp32_uart_write_line(uart, "list -a");
}

void esp32_uart_stop(Esp32Uart* uart) {
    uart->mode = Esp32ModeIdle;
    esp32_uart_write_line(uart, "stopscan");
}
