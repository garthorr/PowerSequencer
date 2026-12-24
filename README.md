# PowerSequencer Master Bridge

PowerSequencer is a professional-grade master control bridge for Digital Loggers Web Power Switch units. It coordinates multiple AV racks, providing synchronized power sequencing and detailed telemetry monitoring from a single interface.

This project is built on a **modular architecture** designed for high stability and industrial deployment on **ESP32**, **Olimex ESP32-POE**, or **Waveshare ESP32-P4-ETH** hardware.

## Features

*   **Sequential Power Control**: Staggers power commands across racks with a 1.5s delay to manage inrush current. Racks power **on** in list order and **off in reverse**, so the last rack on (typically amplifiers) is the first off, avoiding speaker thumps.
*   **Deep Telemetry**: Real-time status for the whole system, individual racks, and **individual outlets** (including names and states).
*   **Wired Reliability**: Native support for LAN8720 (WT32-ETH01 / Olimex) and IP101 (ESP32-P4-ETH) PHYs for mission-critical wired networking.
*   **Web-Based Configuration**: Manage rack names, IP addresses, and even GPIO pin assignments directly through the dashboard. Settings persist in non-volatile memory.
*   **Hardware Integration**: Physical master and per-rack toggle buttons, plus real-time NeoPixel status LEDs.
*   **Diagnostic Logging**: A ring buffer of recent events (offline reasons, HTTP errors, state changes, boot reset reason) served at `/log` — no serial cable needed.
*   **OTA Updates**: Reflash over the LAN from the Arduino IDE / arduino-cli (shows up as a Network Port).
*   **Production Ready**: Strip polling and commands run on a background task, so the web UI, buttons, and LEDs stay responsive even when units are offline. A rack is only reported OFFLINE after 3 consecutive failed polls, failed commands are retried once, and a watchdog restarts the bridge if its network task ever stalls (racks keep their power state across a bridge restart).

---

## Hardware Setup

The bridge is designed to be a reliable hardware appliance.

### Buttons
*   **Master Button**: If any reachable rack has power, one press sequences **all racks OFF**; otherwise it sequences **all racks ON**. This works even while a rack is offline. Presses during a running sequence are ignored.
*   **Rack Buttons**: Each button toggles its individual rack (a rack that isn't fully on is switched on).
*   All buttons are momentary switches wired between the GPIO and **GND**. Internal pull-ups are used, except on classic-ESP32 GPIOs 34-39, which have none: buttons there need an external 10k resistor to 3.3V.
*   A press only counts after the input has been stable for 40 ms, so electrical noise on long button wires can't switch power. A button that reads as pressed at boot is ignored until released (and logged), so a stuck button can't toggle racks after a power blip.

### Status LEDs (NeoPixel / WS281x)
One pixel per rack, data line on a single GPIO. The color order and data rate are set by `LED_TYPE` in `Config.h` — the default `NEO_RGB + NEO_KHZ800` matches Adafruit's RGB thru-hole NeoPixels; use `NEO_GRB + NEO_KHZ800` for most SMD strips/pixels. If LEDs stop updating (stuck/garbled colors) rather than just showing swapped colors, try `NEO_KHZ400`.
*   **Green**: Rack is ON.
*   **Dim Red**: Rack is OFF.
*   **Orange**: Mixed outlet states.
*   **Flashing Blue**: A command is in progress: all racks during a sequence, or a single rack after its button or web control is used.
*   **Flashing Red**: Rack is offline.
*   **Dim White**: Connecting (just after boot, before the first poll).
*   **Flashing Purple**: OTA update in progress.

### Default Pinout (WT32-ETH01 / Olimex / classic ESP32)
*   **Master Button**: IO12
*   **Rack Buttons** (racks 1-7): GPIOs 35, 36, 39, 15, 4, 32, 33
*   **LED Data**: IO14

### Default Pinout (Waveshare ESP32-P4-ETH)
The classic-ESP32 pins above don't exist on the P4 header, so this board uses its own map (selected automatically by `ETH_BOARD` in `Config.h`):
*   **Master Button**: GPIO15
*   **Rack Buttons** (racks 1-7): GPIOs 16, 17, 18, 19, 20, 21, 22
*   **LED Data**: GPIO14

All pin assignments are just firmware defaults — they can be changed at runtime from the dashboard under **Settings → Hardware Pins** (stored in flash, survives reflashes). The bridge only accepts GPIOs that are safe on the selected board (never the Ethernet, flash or USB pins), rejects a pin assigned twice, and offers **Reset to Defaults**. Invalid saved pins fall back to the defaults at boot.

---

## Web Dashboard

Open the bridge's IP address in a browser:

*   **System banner** with overall state and SEQUENCE ON / OFF controls.
*   **Per-rack cards** showing the rack's state (ON / OFF / MIXED / OFFLINE / working…), live current draw (`— A` when the strip has no current sensor), the offline reason, per-rack ON/OFF, a link to the strip's own admin page, and an expandable outlet list with click-to-rename.
*   Power-off actions (SEQUENCE OFF, rack OFF) ask for confirmation.
*   A banner appears if the bridge stops responding, and after saving settings the page waits for the bridge to restart and reloads itself.
*   **Settings** for rack names/IPs (up to 8 racks, validated before saving) and hardware pin assignments.
*   The footer shows the last update time, firmware version, uptime, the bridge's IP and a **Debug log** link (see Diagnostics).

## Diagnostics

When something misbehaves, open **`http://<bridge>/log`** (also linked from the dashboard footer). It holds the most recent events with uptime timestamps:

*   Rack online/offline transitions with the exact cause (HTTP error code, timeout, auth rejection, or JSON parse failure with a payload snippet).
*   Which current-sensor endpoint each strip answered on, including the raw payload behind the parsed amps value.
*   Global state transitions (with per-rack offline reasons when entering the error state), queued/failed commands, and OTA events.
*   Boot reset reason (power-on / software / crash / watchdog / brownout).

The same details are exposed per-rack in `/status` (`last_error`, `amps_debug`) and shown in the dashboard, along with bridge health (`uptime_s`, `heap_free`, `heap_min`, `net_stack_free`, `network_up`). The log lives in RAM and starts fresh each boot; everything is mirrored to Serial at 115200 baud.

The current-sensor search tries `/restapi/meter/values/` first, then several legacy paths, and only accepts an endpoint that returns an actual number. If none does, it retries every 60 seconds and the dashboard shows `— A`.

## HTTP API

| Endpoint | Method | Description |
| --- | --- | --- |
| `/` | GET | Web dashboard |
| `/status` | GET | Full system state as JSON (racks, outlets, current, errors, pins) |
| `/log` | GET | Diagnostic log (plain text) |
| `/on`, `/off` | POST | Sequence all racks on/off (409 if a sequence is already running) |
| `/rack/{i}/on`, `/rack/{i}/off` | POST | Control a single rack |
| `/rack/{i}/outlet/{o}/rename` | POST | Rename an outlet (`{"name":"..."}`, 1-32 ASCII characters); returns 202 and runs in the background |
| `/save_config` | POST | Save rack list (JSON array of `{name, ip}`), then restart |
| `/save_pins` | POST | Save GPIO assignments (`{master, led, rack:[...]}`) or `{"reset":true}`, then restart |

Power commands are **POST-only**: a `GET` returns 405. This stops link previews, browser prefetching or a revisited bookmark from switching equipment.

Every POST must also send an **`X-Requested-With` header** (any value), or it gets 403. Browsers won't let another website add that header, so a malicious page open on a computer on your network can't switch racks or change settings. Example:

```bash
curl -X POST -H 'X-Requested-With: curl' http://<bridge>/off
```

Errors come back as plain-text messages with a 4xx/5xx status.

---

## Usage (Simulation)

For development or testing without hardware:

1.  **Install Dependencies**: `pip install flask requests`
2.  **Start Simulator**: `python3 tools/simulator/main.py`
3.  **Access UI**: Open `http://localhost:8003`

---

## Firmware Deployment (ESP32)

1.  Open `firmware/MasterBridge/MasterBridge.ino` in the Arduino IDE.
2.  Install the **ArduinoJson** (version 7 or newer) and **Adafruit NeoPixel** libraries from the Library Manager.
3.  Edit `Config.h` to set your networking mode (Wired/Wi-Fi) and credentials.
    *   Optional: set `USE_STATIC_IP` to `1` and fill in `STATIC_IP` / `STATIC_GATEWAY` / `STATIC_SUBNET` / `STATIC_DNS` to give the bridge a fixed address (default is DHCP).
    *   For wired Ethernet boards, also set `ETH_BOARD` to match your hardware:
        *   `ETH_BOARD_WT32_ETH01_OLIMEX` — WT32-ETH01 / Olimex ESP32-POE (LAN8720 PHY)
        *   `ETH_BOARD_ESP32_P4_ETH` — Waveshare ESP32-P4-ETH (IP101 PHY)
    *   ESP32-P4 boards require **arduino-esp32 core 3.x or newer** (install/update the "esp32" board package via Boards Manager).
    *   Set your Digital Loggers credentials (`DLI_USER` / `DLI_PASS`).
4.  Flash to your hardware over USB.
    *   Wi-Fi builds (`USE_ETHERNET 0`) fill about 97% of the default app partition. If a build reports it is too big, choose **Tools → Partition Scheme → Minimal SPIFFS (1.9MB APP with OTA)**. Ethernet builds fit comfortably (P4 about 79%, WT32-ETH01 about 70%).
5.  Subsequent updates can go **over the air**: the bridge appears as a Network Port (`powersequencer`) in the Arduino IDE. Set `OTA_PASSWORD` in `Config.h` to require authentication.

### Updating the embedded dashboard
The web UI is embedded in the firmware as `Dashboard.h`, generated from `web/control-dashboard.html`. After editing the HTML, regenerate it:

```bash
python3 tools/embed_dashboard.py          # rewrite Dashboard.h
python3 tools/embed_dashboard.py --check  # fail if Dashboard.h is stale
```

---
*Note: This system strictly interfaces with real Digital Loggers hardware via the REST API. Ensure "Allow REST-style API" is enabled on your power strips.*
