# ESP32 Marauder integration

This board is only needed for **WiFi** tracking. Bluetooth uses the
Flipper's own radio instead (see
[`src/helpers/ble_scan.c`](../src/helpers/ble_scan.c)) - most Marauder
boards are built on an ESP32-S2, which is WiFi-only silicon with no
Bluetooth radio at all, so there's no `blescan` to plug into on this
board even if we wanted to route Bluetooth through it too.

The Flipper app talks directly to the **stock, unmodified**
[justcallmekoko/ESP32Marauder](https://github.com/justcallmekoko/ESP32Marauder)
firmware's own serial CLI - there's no companion sketch to flash here, and
no fork/patch of Marauder either. This directory just documents the wiring
and exactly which parts of Marauder's CLI the app drives.

## Flashing Marauder itself

Use Marauder's own install path - don't build it from this repo:

1. Grab a prebuilt `.bin` for your exact board from the
   [ESP32Marauder releases page](https://github.com/justcallmekoko/ESP32Marauder/releases),
   or build from source per the
   [Getting Started wiki page](https://github.com/justcallmekoko/ESP32Marauder/wiki/getting-started).
2. Flash it with `esptool.py`, PlatformIO, or one of the community web
   flashers linked from the
   [Update Firmware wiki page](https://github.com/justcallmekoko/ESP32Marauder/wiki/update-firmware).
3. Confirm it boots to the Marauder menu/banner on its own screen (if the
   board has one) before wiring it to the Flipper.

## Wiring

| Flipper GPIO pin | ESP32 pin |
| --- | --- |
| 13 (TX) | RX0 (GPIO3) |
| 14 (RX) | TX0 (GPIO1) |
| GND | GND |

Power the board however you normally do (its own USB, or 3V3 from the
Flipper's GPIO header if your board is happy running off that rail).
Marauder's serial CLI runs at **115200 8N1** and is available over the
same UART used for USB serial - wiring into pins 1/3 works alongside (or
instead of) a USB connection.

## What the app actually sends/parses

Everything here was checked directly against `CommandLine.cpp` /
`WiFiScan.cpp` in the ESP32Marauder source (the wiki text lags the code in
a few places), and is implemented in
[`src/helpers/esp32_uart.c`](../src/helpers/esp32_uart.c):

| Action | Command(s) sent | What comes back |
| --- | --- | --- |
| Connectivity check | `channel` | A bare channel number - Marauder always echoes it, even with no args, so it doubles as a side-effect-free ping. |
| WiFi discovery | `scanall`, then `list -a` + `list -c` every ~2s | `[<idx>][CH:<ch>] <essid> <rssi>` per AP; `[<idx>] <essid> <rssi>:` group header + two-space-indented `[<idx>] <mac>` per station under it |
| WiFi tracking | `channel -s <n>` (the AP's real channel) then `foxhunt -w <idx>`, then `list -a` every ~2s | Same `list -a` rows, matched back by list index (not Marauder's own `(selected)` marker - see below) |
| Stop | `stopscan` | - |

A few real limitations fall out of this that are worth knowing about:

- **No BSSID over serial.** Marauder's live AP list only exposes SSID +
  RSSI + channel, never the BSSID (there's a fuller `info -a <idx>` dump
  that does include it, but only on-demand, not live). So WiFi "devices"
  in this app are identified by SSID + Marauder's own list index, not by
  MAC.
- **No per-station RSSI at all.** `list -c` only ever prints a station's
  MAC, never a signal strength - that's a hard protocol limit on
  Marauder's side, not a parsing gap here. Tracking a client tracks its
  parent AP as a proxy instead.
- **Channel restriction is a hint for discovery, a hard lock for
  tracking.** Marauder's `scanall` background loop re-hops channels on its
  own regardless of `channel -s`, so picking a specific WiFi channel for
  discovery only biases which channel scanning *starts* on. Tracking is
  different: the app sends `channel -s <n>` itself right before
  `foxhunt -w`, using the AP's actual discovered channel, and that lock
  does hold.
- **Fox Hunt's own channel-lock and `(selected)` marker are unreliable
  over serial.** Marauder's `foxhunt` command drives its own display, not
  serial - `WiFiScan::runFoxHunt()`'s channel-lock logic is wrapped
  entirely in `#ifdef HAS_SCREEN`, so it may be a no-op on a headless
  board (hence locking the channel ourselves above). The `(selected)` text
  suffix `list -a` is supposed to add to the tracked row also isn't
  reliably observed in practice, so the app matches the tracked AP by its
  list index instead of that marker - the index is stable and doesn't
  depend on selection state.

Polling is throttled to once every ~2 seconds (see
[`src/helpers/signal_source.c`](../src/helpers/signal_source.c)) - faster
polling floods Marauder's serial command parser and the RSSI stops
updating.

## Verifying it's alive

Open a serial monitor at 115200 baud, type `channel`, press enter - you
should get a number back (Marauder's current WiFi channel). That's the
same handshake the Flipper app does before starting the "GO" screen for
WiFi.
