# ToGrill BGN 3520 BLE Protocol & ESP32 Wi-Fi Bridge Specification

> **Purpose:** Technical reference and architectural blueprint for generating custom ESP32 firmware (BLE-to-Wi-Fi bridge) and companion web/mobile applications for the **ToGrill BGN 3520** smart grill controller.

> **Revision note (2026-11-30):** Sections 2–4 were corrected against a live BGN 3520 unit and against the `elupus/togrill-bluetooth` source (`services.py`, `packets.py`) plus the Home Assistant `togrill` integration. Three earlier claims were wrong: the checksum is **XOR**, not an 8-bit sum; `0xA6` is a *settings* write, not a required handshake; and telemetry is **polled by request writes**, not streamed unprompted. Byte layouts marked **verified** below were captured from the device.

---

## 1. Device Overview & Identification

* **Device Label / Activation Code:** `BGN 3520`
* **Companion Ecosystem:** ToGrill (OEM smart BBQ thermometer & pit controller hardware family)
* **Hardware Role:** Active BBQ/smoker temperature monitor and grill controller (supports multiple temperature probes and closed-loop target/range regulation depending on firmware mode).
* **Primary Radio Interface:** Bluetooth Low Energy (BLE) GATT Server.
* **Connection Constraint:** Single-client BLE peripheral. Any active smartphone connection (e.g., official ToGrill app) must be disconnected before the ESP32 BLE client can discover and subscribe to notifications.
* **Advertised Name (verified):** The tested unit advertises as **`FC2`**, not `BGN 3520`. Match on the service UUID `0xCEE0` rather than on a device name; keep name matching only as a fallback.
* **Tested Unit (verified):** firmware v1.6, `probe_count = 2`, ambient channel present, function type 5.

---

## 2. BLE GATT Service & Characteristics

All communication between the ESP32 (BLE Central/Client) and the BGN 3520 (BLE Peripheral/Server) occurs over a single custom 16-bit base UUID service (`0xCEE0`).

| Role | Short UUID | Full 128-bit UUID | Properties | Function |
| :--- | :--- | :--- | :--- | :--- |
| **Primary Service** | `0xCEE0` | `0000cee0-0000-1000-8000-00805f9b34fb` | — | Core ToGrill GATT Service |
| **TX Characteristic (Write)** | `0xCEE1` | `0000cee1-0000-1000-8000-00805f9b34fb` | `Write` / `Write Without Response` | Send handshake, target temperatures, min/max ranges, timers, and alarm silence commands |
| **RX Characteristic (Notify)** | `0xCEE2` | `0000cee2-0000-1000-8000-00805f9b34fb` | `Notify` (CCCD `0x2902`) | Stream live probe temperatures, battery level, device status, and alarm events |

---

## 3. Binary Packet Framing & Protocol Specification

Every command sent to `0xCEE1` and every notification received on `0xCEE2` follows a structured binary frame beginning with `0x55 0xAA`.

### 3.1 Frame Layout

| Byte Offset | Field | Size | Endianness | Description |
| :--- | :--- | :--- | :--- | :--- |
| `0..1` | **Magic Header** | 2 bytes | Fixed | Always `0x55 0xAA` |
| `2..3` | **Payload Length** | 2 bytes | Big-Endian | Byte count of `Command + Payload` only. Excludes the 2 magic bytes, the 2 length bytes, and the checksum. Total frame size is therefore `length + 5`. |
| `4` | **Command / Type** | 1 byte | — | Message type identifier (see table below) |
| `5..N-1` | **Payload** | Variable | Big-Endian | Command arguments, probe indices, or raw sensor values |
| `N` | **Checksum** | 1 byte | — | **XOR** of every preceding byte in the frame, magic and length bytes included (`reduce(xor, bytes[0..N-1])`) |

**Checksum is XOR, not a sum.** Earlier revisions of this document said "8-bit sum"; that is incorrect, and the document's own example packet disproves it. For `55 AA 00 03 A6 01 FF`, XOR yields `0xA4` (the trailing byte actually transmitted) while a sum yields `0xA8`. The reference implementation is `wrap_payload()` / `unwrap_payload()` in `elupus/togrill-bluetooth`'s `services.py`:

```python
def wrap_payload(data: bytes) -> bytes:
    payload = chain([0x55, 0xAA], len(data).to_bytes(2, "big"), data)
    payload, payload_copy = tee(payload, 2)
    checksum = reduce(xor, payload_copy)
    return bytes(chain(payload, [checksum]))
```

Receivers must reject a frame whose declared length does not equal `total_length - 5`, or whose XOR does not match.

### 3.1.1 Telemetry Is Polled, Not Streamed

There is **no handshake or authorization step.** The sequence after connecting is:

1. Enable notifications on `0xCEE2` (CCCD `0x2902` = `0x0001`).
2. Write a **request** frame to `0xCEE1` for each data type wanted. The device answers each request with one notification of the matching type.
3. Repeat the request on whatever interval the application needs. Nothing arrives unprompted.

| Request (payload written to `0xCEE1`) | Answered by |
| :--- | :--- |
| `A0 00 00` | `0xA0` device status notification |
| `A1 00` | `0xA1` temperature notification |
| `A8 <probe> 00` | `0xA8` alarm-configuration notification for that probe |

Wrapped, the temperature request is `55 AA 00 02 A1 00 FE`.

### 3.1.2 Temperature Encoding

A 16-bit big-endian raw value decodes as:

* `0xFFFF` — probe disconnected or value unset. Render as unavailable, never as a number. (`0x0FFF` is also treated as a sentinel by some OEM siblings; harmless to reject as well.)
* raw `> 32768` — subtract `32768`, then divide by `10`. The high bit is a flag, not magnitude.
* otherwise — divide by `10`.

### 3.2 Known Command & Notification Codes

All offsets below are **relative to the payload**, where offset `0` is the type byte itself.

| Hex Code | Direction | Message Type | Description & Payload Notes |
| :--- | :--- | :--- | :--- |
| `0xA0` | `RX` / request `TX` | **Device Status** | Battery, firmware version, probe count, ambient flag, alarm settings. **Verified.** |
| `0xA1` | `RX` / request `TX` | **Live Probe Temperatures** | Sequence of 16-bit readings: probes first, ambient last. **Verified.** |
| `0xA3` | `TX (0xCEE1)` | **Target / Range Configuration** | Sets per-probe target (`subtype 0x01`) or min/max range (`subtype 0x00`). Also `0x03` for grill type + taste. Device acks with an `0xA3` notification. |
| `0xA5` | `RX` and `TX` | **Probe Message / Silence Alarm** | `RX`: probe index + status code. `TX`: `A5 05` silences a ringing buzzer (temperature and timer alarms both). |
| `0xA6` | `TX (0xCEE1)` | **Set Unit & Alarm Interval** | **Not a handshake.** `A6 <unit> <interval>`, `0xFF` = leave unchanged. The document's old example `55 AA 00 03 A6 01 FF A4` simply switches the unit to Fahrenheit. Telemetry works without ever sending this. |
| `0xA7` | `TX (0xCEE1)` | **Set Probe Timer** | `A7 <probe> <unknown=1> <seconds:2>`. Device acks with an `0xA7` notification. |
| `0xA8` | `TX` request / `RX` | **Alarm Configuration Readback** | Write `A8 <probe> 00` to read a probe's target/range, grill type, taste, and timer back from the device. **Verified — this is how to read the current target temperature.** |
| `0xAA` | `RX (0xCEE2)` | **Unidentified** | 5-byte payload, observed once per connection: `AA FF 00 FF FF` on first connect, `AA FF 64 FF FF` thereafter. Not present in `elupus/togrill-bluetooth`. Byte 2 moving `0 → 100` fits a percentage (fan duty or cook progress are both plausible), but this is unconfirmed — do not rely on it. |

### 3.3 `0xA0` — Device Status (verified)

| Offset | Size | Field | Notes |
| :--- | :--- | :--- | :--- |
| `0` | 1 | Type | `0xA0` |
| `1` | 1 | Battery | Percentage, `0–100` |
| `2` | 1 | Version major | |
| `3` | 1 | Version minor | |
| `4` | 1 | Unknown | `0x00` observed |
| `5` | 1 | Bitfield | bits `0–3` = function type, bits `4–6` = probe count, bit `7` = ambient channel present |
| `6` | 1 | Alarm interval | Optional; defaults to `5` when absent |
| `7` | 1 | Alarm sound | Optional; `1` = enabled |

Captured from the unit: `A0 12 01 06 00 A5 05 01 01 02 FF FF 00` → battery 18%, firmware v1.6, bitfield `0xA5` = function type 5, probe count 2, ambient present.

### 3.4 `0xA1` — Probe Temperatures (verified)

Payload is the type byte followed by **N** 16-bit big-endian readings. Per the Home Assistant `togrill` integration, the ordering is:

* indices `0 .. probe_count-1` — food/pit probes, matching probe numbers `1 .. probe_count`
* **last index** — the ambient channel, when `0xA0` reports the ambient bit

The BGN 3520 always sends 7 readings regardless of `probe_count`, so unused slots read `0xFFFF`. Do not infer probe count from the packet length; take it from `0xA0`.

Captured: `A1 00 E9 FF FF FF FF FF FF FF FF FF FF 01 1C` → probe 1 = 23.3 °C, probe 2 unplugged, ambient = 28.4 °C.

### 3.5 `0xA8` — Alarm Configuration Readback (verified)

Write `A8 <probe> 00` to `0xCEE1`; the device replies with a 13-byte `0xA8` payload. Probe `0` is the grill/ambient channel, probes `1..N` are the thermometer channels.

| Offset | Size | Field | Notes |
| :--- | :--- | :--- | :--- |
| `0` | 1 | Type | `0xA8` |
| `1` | 1 | Probe | `0` = grill/ambient channel |
| `2` | 1 | Alarm type | `0` = min/max range, `1` = single target, `0xFF` = nothing configured |
| `3..4` | 2 | Temperature 1 | Target when type `1`, minimum when type `0`. `0xFFFF` = unset, scaled ÷10 |
| `5..6` | 2 | Temperature 2 | Maximum when type `0`. `0xFFFF` = unset, scaled ÷10 |
| `7..8` | 2 | Grill type | `0` = unset; see `GrillType` enum (1 = beef … 15 = mark C) |
| `9..10` | 2 | Taste | `0` = unset; 1 = rare … 5 = well done |
| `11..12` | 2 | Timer | Seconds |

Captured from the unit:

* `A8 01 01 02 4E FF FF 00 00 00 00 00 00` → probe 1, type `1` (single target), **target 59.0 °C**, no timer.
* `A8 00 04 08 E8 FF FF 00 00 00 00 00 00` → probe 0 (grill/ambient), alarm type `4`, temperature 1 = 228.0 °C. **Type `4` is undocumented** — only `0` and `1` appear in the reference library. 228.0 °C is most likely an ambient over-heat limit rather than a user setpoint; treat it as unidentified until confirmed.
* `A8 02 FF FF FF FF FF 00 00 00 00 00 00` → probe 2, nothing configured.

### 3.6 `0xA3` — Writing Target or Range

| Subtype (offset `2`) | Payload |
| :--- | :--- |
| `0x00` range | `A3 <probe> 00 <min:2> <max:2>` |
| `0x01` target | `A3 <probe> 01 <target:2> 00 00` |
| `0x03` grill data | `A3 <probe> 03 <grill_type:2> <taste:2>` |

Temperatures are `round(°C × 10)` big-endian, `0xFFFF` to clear. Target and range are mutually exclusive on a given probe: writing one clears the other. The device answers with an `0xA3` notification whose second payload byte is `0` on failure.

### 3.7 `0xA5` — Probe Status Codes (RX)

Payload is `A5 <probe> <message>`:

`0` acknowledge · `1` device low power · `2` device high temp · `3` below minimum · `4` above maximum · `5` probe alarm · `6` probe disconnected · `7` ignition failure · `8` ambient low temp · `9` ambient overheat · `10` ambient cool down · `12` probe timer alarm

---

## 4. Target Temperature & Active Grill Control Behavior

The protocol supports writing temperature setpoints per probe, with two distinct operational behaviors depending on how the BGN 3520 firmware maps probe channels:

1. **Mutually Exclusive Setpoint Modes:**
   * **Single Target (`target`):** Sets a specific target temperature (e.g., `110.0°C`).
   * **Min/Max Range (`range`):** Sets a lower and upper temperature window (`min_temp`, `max_temp`). Setting a single target clears any active range on that probe, and vice versa.
2. **Controller vs. Thermometer Channel Mapping:**
   * **Pit / Ambient Probe (typically Probe 1):** On active grill/smoker controllers using the ToGrill stack, setting the target temperature on the primary pit probe updates the controller's active closed-loop regulation setpoint (fan speed / heater duty cycle) in addition to alarm thresholds.
   * **Food Probes (Probes 2+):** Typically operate in monitor/alarm mode, triggering `probe_alarm`, `probe_below_minimum`, or `probe_above_maximum` events when thresholds are crossed.
3. **No Fan or Ignition State in the Protocol:** Nothing in `0xA0`–`0xA8` reports fan on/off, fan duty cycle, heater output, or ignition state, and the Home Assistant `togrill` integration exposes no fan, switch, or climate entity at all — only sensors and numbers. The only candidate is the unidentified `0xAA` notification (section 3.2). Assume fan state is unavailable unless a sniffing session proves otherwise.
4. **Reading the Current Target:** Use the `0xA8` readback (section 3.5), one write per probe. There is no notification that volunteers the active setpoint.
5. **OEM Extension Verification (Optional Sniffing Workflow):**
   * Standard `target` and `range` commands are already implemented in the open-source `elupus/togrill-bluetooth` library.
   * If the BGN 3520 requires proprietary bytes for auxiliary features (manual fan override, ignition trigger, power off), capture a BLE HCI Snoop Log on Android while adjusting those settings in the official ToGrill app and inspect `0xCEE1` writes in Wireshark.

---

## 5. ESP32 BLE-to-Wi-Fi Bridge Architecture

To expose the BLE-only BGN 3520 over Wi-Fi for a custom web dashboard, mobile app, or smart home integration, the ESP32 firmware should implement a dual-radio state machine:

### 5.1 Firmware Modules (Arduino / ESP-IDF)

1. **BLE Central Manager (`NimBLE-Arduino` recommended for low RAM/flash overhead):**
   * Scan for device advertising name/MAC matching the BGN 3520 (or service UUID `0xCEE0`).
   * Connect, discover `0xCEE0`, subscribe to `0xCEE2` (`0x2902` CCCD = `0x0001`), then poll with request writes to `0xCEE1` (`A1 00` for temperatures, `A0 00 00` for status, `A8 <probe> 00` for setpoints). Do not send `0xA6` unless the intent is to change the device's unit or alarm interval.
   * Implement automatic exponential-backoff reconnection if the BLE link drops, and pause BLE scanning once connected to keep Wi-Fi coexistence stable.
2. **Protocol Codec & State Store:**
   * Reassemble incoming `0xCEE2` frames, validate `0x55 0xAA` header and checksum, and update an in-memory thread-safe struct holding:
     * `probe_temps[N]` (float °C/°F, `null` when `0xFFFF`/`0x0FFF`)
     * `probe_targets[N]` & `probe_ranges[N]`
     * `battery_pct` & `active_alarms`
     * `ble_connected` & `last_seen_ms`
   * Serialize outgoing `0xA3` (set target/range) and `0xA5` (silence alarm) frames into a TX queue written safely to `0xCEE1`.
3. **Wi-Fi & Local API Layer (`ESPAsyncWebServer` + `ArduinoJson`):**
   * **Wi-Fi Provisioning:** WiFiManager captive portal fallback + mDNS (`http://togrill-bridge.local`).
   * **REST API Endpoints:**
     * `GET /api/status` — Returns JSON telemetry (probe temperatures, targets, battery, connection state).
     * `POST /api/probe/{id}/target` — Accepts `{"target": 110.0}` and queues `0xCEE1` write.
     * `POST /api/probe/{id}/range` — Accepts `{"min": 105.0, "max": 120.0}` and queues `0xCEE1` write.
     * `POST /api/alarm/silence` — Queues `0xA5` alarm silence packet.
   * **Real-Time Push (WebSockets or SSE):** Broadcast JSON telemetry updates on `/ws` whenever `0xA1`/`0xA0` packets arrive so the custom frontend updates with sub-second latency.
   * **Optional MQTT / Home Assistant Discovery:** Publish state topics and subscribe to command topics if integrating alongside Home Assistant.
4. **Embedded Web UI (LittleFS / SPIFFS):**
   * Serve a single-page responsive dashboard directly from ESP32 flash (live temperature gauges, cook time-series chart, target temperature sliders, and alarm silence button) so no external cloud server is required.

---

## 6. Reference Ecosystem & Validation Tools

* **Open-Source Protocol Reference:** `elupus/togrill-bluetooth` (Python library powering the official Home Assistant `togrill` integration — authoritative reference for exact byte layouts of `0xA0`–`0xA6` packets).
* **ESPHome Alternative:** ESP32 `ble_client` configurations for OEM siblings (AT-02 / Rubicson Pro-05) demonstrate raw `0xCEE1` / `0xCEE2` handling in YAML.
* **Validation Workflow:**
  1. Test `target` write (`togrill-bluetooth connect <MAC> target 1 110.0`) from a PC/Raspberry Pi to verify BGN 3520 screen and fan/heater response.
  2. Flash ESP32 BLE-to-Wi-Fi bridge firmware and verify `GET /api/status` and `POST /api/probe/1/target` via `curl` or the embedded Web UI.

---

## 7. Prompt Guidance for Future Claude Code / App Generation Skill

When instructing Claude to build a reusable skill or generate the codebase from this specification:

* **Target Stack:** Specify **ESP32 (PlatformIO + Arduino framework + `NimBLE-Arduino` + `ESPAsyncWebServer` + `ArduinoJson`)** for the firmware, paired with either an **embedded LittleFS web app** (HTML/JS/Chart.js) or a **React/PWA frontend** communicating over local REST + WebSockets.
* **Critical Protocol Guardrails to Enforce in Generated Code:**
  * Always enable notifications (`0x2902`) on `0xCEE2` **before** writing any request to `0xCEE1`.
  * Poll for telemetry; nothing arrives unprompted. No handshake exists, and `0xA6` must not be sent as one — it rewrites the device's temperature unit.
  * Validate incoming frame headers (`0x55 0xAA`), the declared length (`total - 5`), and the **XOR** checksum before mutating state.
  * Treat `0xFFFF` and `0x0FFF` temperature readings as `disconnected` rather than numeric temperatures.
  * Read `probe_count` and the ambient flag from `0xA0`; the ambient reading is the **last** value in `0xA1`, not the first.
  * Enforce mutual exclusivity between `target` and `range` commands on the same probe.
  * Disable or throttle BLE scanning while connected to prevent 2.4 GHz radio contention with ESP32 Wi-Fi.
