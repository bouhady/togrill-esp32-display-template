# ToGrill BGN 3520 → ESP32 OLED display

An ESP32 with a built-in 0.96" SSD1306 OLED that connects to a **ToGrill BGN 3520**
BBQ controller and an **AT-02 / AT-20** of the same family over BLE, shows their
probe temperatures, targets, battery and alarm state on the display, and mirrors
all seven channels to Firebase so a phone can watch the cook and move the grill
target from anywhere.

The display works on its own: with no Wi-Fi configured the cloud half simply
stays idle.

## Setup (template)

This is a template copy: personal values are replaced by `YOUR_...`
placeholders. Open the repo with Claude Code and ask it to "set this project up
for me" — [`CLAUDE.md`](CLAUDE.md) lists every placeholder, where it lives, how
to get its value and in what order. Doing it by hand? Follow the same file.

```
 ▁▃▅▇ LIVE +A  2/3            46% ▭     signal bars, link state, page, battery
 🌡 GRILL                        ⊕      grill/ambient reading + its target
    70.5°C                     20C
  P2 25.9>46       A1 3.0C             two probes per page, 3s pages.
                                        P = grill, A = second unit,
                                        X = nothing plugged in
 TGT 20.0C               +50.5C
 [████████████████████████████]        progress toward the grill target
```

## Hardware

| Part | Detail |
| :--- | :--- |
| Board | Generic "ESP32 + CH340C + 0.96 OLED", ESP32-D0WD-V3, 4MB flash |
| Display | SSD1306 128x64, I2C address `0x3C` on SDA 21 / SCL 22 |
| Grill | ToGrill BGN 3520, firmware v1.6, 2 probes + ambient channel |
| Second unit | Optional AT-02 / AT-20 of the same family, probes only |

## Layout

```
firmware/ToGrillDisplay/   the sketch: BLE codec, OLED UI, Wi-Fi, Firebase sync
firmware/HelloWorld/       minimal OLED smoke test
web/                       the dashboard, plain HTML/JS, served by Firebase Hosting
database.rules.json        Realtime Database security rules
docs/firebase-setup.md     console steps, CLI commands, the device token
```

## Build & flash

```sh
arduino-cli core install esp32:esp32
arduino-cli lib install U8g2 NimBLE-Arduino WiFiManager
cp firmware/ToGrillDisplay/secrets.h.example firmware/ToGrillDisplay/secrets.h  # then edit
arduino-cli compile -b esp32:esp32:esp32:PartitionScheme=min_spiffs firmware/ToGrillDisplay
arduino-cli upload -b esp32:esp32:esp32:PartitionScheme=min_spiffs,UploadSpeed=115200 \
  -p /dev/cu.usbserial-XXXXXX firmware/ToGrillDisplay
```

Two flags that are not optional:

* `PartitionScheme=min_spiffs` — BLE, Wi-Fi and TLS together come to ~1.45MB,
  which overflows the default 1.31MB app slot by 10%. `min_spiffs` gives 1.9MB
  (73% used) and keeps both OTA slots.
* `UploadSpeed=115200` — the default 921600 fails on CH340 cables with
  `Invalid head of packet`.

Changing the partition scheme rewrites the partition table, so the first upload
after this change must be a full flash, not an OTA.

## Protocol

The BGN 3520 exposes service `0xCEE0` with a write characteristic `0xCEE1` and a
notify characteristic `0xCEE2`. Frames are `55 AA <len:2 BE> <payload> <xor>`,
where the length counts the payload only and the checksum is an **XOR** of every
preceding byte.

There is no handshake. After subscribing to `0xCEE2`, poll by writing requests:

| Request | Returns |
| :--- | :--- |
| `A0 00 00` | device status: battery, version, probe count, ambient flag |
| `A1 00` | temperatures: probes first, ambient last, ÷10, `0xFFFF` = unplugged |
| `A8 <probe> 00` | that probe's target/range, grill type, taste, timer |

Writes: `A3 <probe> 01 <target:2> 00 00` sets a single target,
`A3 <probe> 00 <min:2> <max:2>` sets a range. Probe `0` is the grill/ambient
channel and takes a range, not a target.

Nothing in the protocol reports fan or ignition state.

## Second thermometer

The AT-02 / AT-20 units of the same manufacturer speak the identical protocol —
service `0xCEE0`, the same `55 AA` framing, the same `A1 00` temperature request
([`bouhady/at-20-wifi`](https://github.com/bouhady/at-20-wifi) confirms it; what
that sketch calls an auth handshake is just `A0 00 00` and `A1 00` pre-wrapped).

The boot scan therefore classifies every device of the family it sees: a name
starting with `AT-` is the second unit, anything else matching is the grill
controller. If a second unit is found the sketch opens a parallel BLE link to it
and polls its temperatures on the same 2s cycle. Its probes join the carousel as
cells `A1`, `A2`, … and the status bar shows `+A` while the link is up.

Verified on hardware: the boot scan finds `FC2` and `AT-02`, connects to both,
and both report every 2s.

Only temperatures are read from the second unit — no status, no setpoints, so
battery, targets and alarms stay those of the grill controller.

## Coming and going

Neither unit has to be on at boot, and either may walk out of range mid-cook:

* A 3s scan pass repeats every 5s for as long as **any** unit is missing, so a
  controller switched on later joins by itself. While both links are up no scan
  runs at all, and the pass costs the connected unit at most one skipped poll.
* A unit's address is remembered on first sighting, so a dropped link is first
  retried by address every 8s — cheaper and faster than scanning. After three
  failed attempts the address is dropped and the scan pass rediscovers it, in
  case the unit came back under a different address.
* Readings older than 10s leave the display instead of freezing on glass.

Observed live: the AT-02 dropped at `t+40s`, two retries failed, the third
reconnected at `t+60s` — the grill link and its polling were untouched throughout.

Full byte-level notes live in `ToGrill-BGN3520-BLE-protocol-spec.md`, verified
against a real unit. Protocol reference: [`elupus/togrill-bluetooth`](https://github.com/elupus/togrill-bluetooth)
and the Home Assistant `togrill` integration.

## Cloud: Firebase monitoring and remote target

Wi-Fi is provisioned by **WiFiManager** the same way
[`bouhady/at-20-wifi`](https://github.com/bouhady/at-20-wifi) does it: with no
stored credentials the ESP32 raises the `GrillSetupAP` access point and serves a
captive portal; afterwards it reconnects from flash. One difference — the portal
times out after 3 minutes instead of blocking forever, because the display has to
keep working over BLE with no network at all.

### Channel map

| Cloud path | Source |
| :--- | :--- |
| `dev1.ch1`, `dev1.ch2` | BGN 3520 food probes |
| `dev1.ch3` | BGN 3520 grill/ambient — **the control channel the target drives** |
| `dev2.ch1` … `dev2.ch4` | AT-02 food probes |

### Cadence

Every reading that arrives over BLE goes into a per-channel accumulator (sum and
sample count, NaN skipped so an unplugged probe never drags an average toward
zero). Every 10s the firmware averages the window, clears it, and publishes:

| Call | Path |
| :--- | :--- |
| `PUT` | `devices/{id}/telemetry` — `dev1`, `dev2`, `timestamp` |
| `PATCH` | `devices/{id}/status` — `online`, `lastSeen`, `rssi` |
| `PUT` | `devices/{id}/history/{timestamp}` — the same snapshot plus `target` |
| `GET` | `devices/{id}/control/target` — the dashboard's setpoint |

At most **one** request runs per `loop()` pass, so a window's four calls are
spread over the following seconds and the BLE polling never waits on more than a
single HTTP round trip. Timestamps come from NTP (`pool.ntp.org`, UTC epoch
seconds). On any HTTP failure the window is dropped and the next attempt backs
off 2s, 4s, 8s … up to a minute; temperatures keep flowing to the display
throughout.

A new remote target is written to the controller with `A3 00 00 <min> <max>` only
when the value actually changes, so turning the knobs on the controller itself is
not fought over on every poll — the next dashboard change wins.

### Retention

The device prunes `history` itself: keys are snapped to a 10s grid, so it can
null out everything between the last key it proved gone and the current
`now - 24h` cutoff in a single `PATCH`, roughly every 10 minutes. The cursor
means a failed pass or a reboot is caught up rather than orphaning keys. No
query, no Cloud Function — which matters, because Functions are not on the free
Spark plan. The dashboard also prunes on load as a fallback; the rules let an
allowlisted client delete `history` entries but never write or alter one.

### Who can get in

`database.rules.json` ships an **email allowlist** — one address, replace it
with yours. Everything else is denied: clients cannot write `telemetry`,
`history` or `status` at all, and `control/target` is validated as a number in
0–300. The device's Database Secret bypasses rules entirely, which is why the
endpoint certificate is pinned (`google_root_ca.h`) instead of accepting any
certificate: on a strange network, an unvalidated TLS session would hand that
secret to whatever answered the connection.

### Secrets

`firmware/ToGrillDisplay/secrets.h` holds `FIREBASE_ENDPOINT`,
`FIREBASE_AUTH_TOKEN` (legacy Database Secret, sent as `?auth=`), `DEVICE_ID` and
the portal SSID. It is gitignored — copy `secrets.h.example` and fill it in.
`web/firebase-config.js` is the browser-side equivalent and is gitignored too.
Full console walkthrough: `docs/firebase-setup.md`.

## Sketches

* `firmware/ToGrillDisplay/` — the real thing: BLE client, protocol codec, OLED
  UI, plus `wifi_manager_helper.h` and `firebase_sync.h`.
* `firmware/HelloWorld/` — minimal OLED smoke test that scans candidate I2C pin
  pairs.

## Notes

* The controller is a single-client BLE peripheral. Force-close the ToGrill phone
  app or the ESP32 cannot connect.
* The unit advertises as `FC2`, so matching is done on service UUID `0xCEE0`.
* If the second unit connects but never notifies, try
  `NimBLEDevice::setSecurityAuth(false, false, true)` in `setup()` — the
  `at-20-wifi` sketch sets it, this one does not need it for the BGN 3520.
* `kGrillTargetC` is now only the pre-Wi-Fi default target; once Firebase
  answers, `control/target` owns the value.
* `dumpFrameOnce()` prints the OLED framebuffer as ASCII over serial — handy for
  checking layout without a camera.
* A full-flash backup of the board's factory firmware is gitignored; see
  `esp32-stock-firmware-4MB.README.md` for the partition table and restore command.
* The device's full-flash backup was taken under the **default** partition
  table; the firmware now needs `min_spiffs`, so a restore puts the old layout
  back and the next build must be flashed over USB.

## Live deployment

Fill these in once your own Firebase project exists (see `CLAUDE.md`).

| | |
| :--- | :--- |
| Firebase project | `YOUR_FIREBASE_PROJECT_ID` (Spark plan is enough) |
| Dashboard | `https://YOUR_FIREBASE_PROJECT_ID.web.app` |
| Database | `https://YOUR_FIREBASE_PROJECT_ID-default-rtdb.YOUR_DATABASE_REGION.firebasedatabase.app` |
| Device node | `devices/YOUR_DEVICE_ID` (default `grill-01`) |

Redeploy after changing `web/` or the rules:

```sh
firebase deploy --only hosting     # dashboard
firebase deploy --only database    # rules
```

The allowlist in `database.rules.json` holds `YOUR_ALLOWED_EMAIL`; any
other signed-in account gets `PERMISSION_DENIED`, which the dashboard reports on
screen.

## Manual steps

Everything below needs a human — console clicks, secrets, and a cable.

**Firebase console**

1. Create the project, then **Realtime Database → Create database** (note the
   region; the URL looks like
   `https://<project>-default-rtdb.<region>.firebasedatabase.app`).
2. **Authentication → Sign-in method → Google → Enable**, and set a support email.
3. **Project settings → General → Your apps → Web app** — copy the config into
   `web/firebase-config.js` (start from `web/firebase-config.js.example`).
4. **Project settings → Service accounts → Database secrets → Show** — copy the
   legacy secret. If the section is hidden, reveal legacy secrets first.
5. After the first `firebase deploy`, add the Hosting domain to
   **Authentication → Settings → Authorized domains** if sign-in is rejected.

**Deploy**

```sh
npm install -g firebase-tools
firebase login
firebase use --add                 # pick the project, alias it "default"
firebase deploy --only database    # rules
firebase deploy --only hosting     # dashboard
```

**Device**

6. `cp firmware/ToGrillDisplay/secrets.h.example firmware/ToGrillDisplay/secrets.h`
   and fill in `FIREBASE_ENDPOINT`, `FIREBASE_AUTH_TOKEN` and `DEVICE_ID`
   (`grill-01` unless you change it in the dashboard URL too).
7. Flash with the two flags from **Build & flash** above.
8. On first boot join the `GrillSetupAP` access point and pick your Wi-Fi in the
   captive portal. Later boots reconnect on their own.
9. Watch the serial log at 115200: `wifi: connected <ip>`, then
   `firebase: target <n>` once the dashboard has a value.

Details and verification `curl`s: `docs/firebase-setup.md`.
