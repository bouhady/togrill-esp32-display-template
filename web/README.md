# Grill Monitor — web dashboard

A single-page dashboard for the ToGrill → Firebase bridge: live probe
temperatures from both thermometers, the grill target (read **and** write), and
24h charts.

Vanilla HTML/CSS/JS. **No build step, no npm, no bundler, no chart library** —
Firebase Hosting serves this folder as-is, so `firebase deploy` needs nothing but
the files that are already here. The only dependency is the Firebase compat SDK
v10, loaded from gstatic in `index.html`; the chart is drawn on a canvas by
`app.js`. Please keep it that way.

The layout is **zero-scroll**: a phone-sized shell fills the viewport (and is
centred with a border on desktop), and every section sizes itself inside it, so
the target control at the bottom is always reachable without scrolling.

```
web/
  index.html                 markup + the three SDK script tags
  app.js                     all behaviour, in ten commented sections
  styles.css                 dark theme, phone shell, design tokens
  manifest.webmanifest       install metadata (name, colours, icons)
  sw.js                      service worker: offline fallback for the page itself
  icons/                     home-screen icons
  firebase-config.js.example copy to firebase-config.js (gitignored)
  README.md                  this file
```

## Configure

```sh
cp web/firebase-config.js.example web/firebase-config.js
```

Fill in `apiKey`, `authDomain`, `databaseURL`, `projectId` and `appId` from
Firebase console → *Project settings* → *General* → *Your apps* → web app → *SDK
setup and configuration*. These are not secrets — they ship to every browser.
Access is controlled by `database.rules.json`, not by hiding them.

`index.html` loads `firebase-config.js` before `app.js`. If the file is missing
the page does **not** go blank: `app.js` detects `window.firebaseConfig ===
undefined` and renders a "copy firebase-config.js.example" panel instead.

Google Sign-In also needs the serving host in Firebase console →
*Authentication* → *Settings* → *Authorised domains*. `localhost` is there by
default; add your Hosting domain. A missing entry surfaces as an inline
`auth/unauthorized-domain` message on the sign-in screen.

### Which device

`grill-01` by default. Override per URL:

```
https://<host>/?device=grill-02
```

Ids are restricted to `[A-Za-z0-9_-]{1,64}` (Firebase keys cannot contain
`.#$[]/`); anything else falls back to the default. You can also set
`window.defaultDeviceId` in `firebase-config.js`.

## Run locally

Either of these, from the repo root:

```sh
firebase emulators:start          # Hosting on :5000, Realtime Database on :9000
```

```sh
cd web && python3 -m http.server 8000   # then http://localhost:8000
```

The plain HTTP server talks to the **real** project (whatever `databaseURL`
points at), so prefer the emulator while developing against test data. Opening
`index.html` as a `file://` URL will not work — Google Sign-In popups require an
`http(s)` origin.

## Install as an app (PWA)

* **Android / desktop Chrome:** menu → *Install app*.
* **iPhone:** Safari → Share → *Add to Home Screen*.

`sw.js` caches the page, not the data. Own files are network-first, so a deploy
shows up on the next load; the cache is used only when the network fails.
Database traffic bypasses it, so offline the app opens with no readings rather
than old ones. When changing the Firebase SDK version, change it in `sw.js` too
and bump `CACHE`.

The installed app always opens the default device: `?device=` is not kept.

## What the page expects in the database

```
devices/<deviceId>/
  telemetry/
    dev1/       { ch1, ch2, ch3 }          grill controller; ch3 is the control channel
    dev2/       { ch1, ch2, ch3, ch4 }     second thermometer (AT-02), food probes only
    timestamp                              Unix epoch SECONDS
  history/<epochSeconds>/
    { dev1: {ch1,ch2,ch3}, dev2: {ch1,ch2,ch3,ch4}, target }   one entry per 10s
  control/
    target                                 °C, number
    updatedAt                              epoch seconds
    updatedBy                              user email
  status/
    { online, lastSeen, rssi }
```

Every timestamp in the database is **epoch seconds**, never milliseconds; the
page converts once on the way in and works in milliseconds internally.

A channel with no probe plugged in is written as `null`. The page renders those
as `--` and leaves a gap in the chart.

Nothing is required to exist. A fresh database with no `devices/grill-01` node
renders an empty-but-sane dashboard — every Firebase callback coerces its reads
through a `num()` guard that turns anything non-numeric into `null`.

### Reads and writes

| Path | Access |
| :--- | :--- |
| `telemetry`, `status`, `control` | open `on('value')` listeners, attached after sign-in and detached on sign-out |
| `history` | one bounded `once('value')` per session, then in-memory appends |
| `control/target`, `control/updatedAt`, `control/updatedBy` | written by the Save button, in a single `update()` |
| `history/<key>` | deleted by the retention fallback (see below) |

This lines up with `database.rules.json`: the device subtree is readable to any
signed-in user, the three `control` keys are writable with a 0–300 numeric
validation on `target`, and `history/$entry` allows a write only when
`!newData.exists()` — i.e. deletions only, which is exactly what the retention
pass does.

There is deliberately **no** listener on `history` — an unbounded one would
re-download the whole day on every device write. The session loads
`orderByKey().startAt(String(now - 86400))` once and then appends each new point
from the telemetry listener, deduped on `telemetry/timestamp`.

## The chart

**One** canvas chart carries all seven channels plus the target, and the 4×2
chip grid under it is both the readout and the legend.

| Chip | Source |
| :--- | :--- |
| Grill | `dev1.ch3` — the grill/ambient channel the target drives, drawn thicker |
| Target | the current `control/target`, as a dashed horizontal line |
| D1·P1, D1·P2 | `dev1.ch1`, `dev1.ch2` — the controller's food probes |
| D2·P1 … D2·P4 | `dev2.ch1` … `dev2.ch4` — the second thermometer |

| Feature | How it works |
| :--- | :--- |
| Crosshair | drag (or hover, with a mouse) in **Cursor** mode: a dashed vertical line, a dot on every visible series, a timestamp pill at the top, and the chips switch from live values to the values at that moment |
| Toggle a channel | tap its chip; hidden channels dim and drop out of the Y auto-scale, so hiding the grill rescales to the food probes |
| 1h / 6h / 24h | set the window size and re-arm live following |
| Pan | **Pan** mode: drag the time window. Panning back to the newest sample re-arms live following |
| Zoom | the 44×44 − / + buttons scale the window between 5 minutes and 24h, anchored on the right edge |
| Live | `● Live` while the window is pinned to the newest sample with no cursor; `↺ Live` otherwise, and clicking it returns |
| Responsive | one `ResizeObserver` on the canvas wrapper re-sizes the backing store for the device pixel ratio and redraws |

### Resolution

The device writes every 10s, which is denser than the pixels available at any
sane window, so the visible window is averaged into buckets whose size follows
the zoom:

| Window | Bucket | Points drawn |
| :--- | :--- | :--- |
| ≤ 1h | 10s — the raw samples | ~360 |
| ≤ 6h | 1 min | ~360 |
| > 6h | 5 min | ~288 |

A bucket with no sample stays `null` and is drawn as a gap, so an unplugged
probe never becomes a flat line at zero.

Series colours are the mockup's palette: green for the grill, neutral dashed for
the target, and blue / orange / sky / red / teal / amber for the probes.

## Retention fallback

**The device prunes its own history. This is only a safety net** for when it has
been offline, crashed mid-prune, or is running a build that does not prune.

Once per page load, after the history load finishes, `purgeOldHistory()` asks for

```js
history.orderByKey().endAt(String(now - 86400 - 1)).limitToFirst(500)
```

— a separate query, because the load query *starts at* the cutoff and therefore
can never see stale keys — and deletes whatever comes back in one `update()`
with `null` values. The 500-key cap means a huge backlog cannot hang the page;
the next page load takes the next batch. If the database rules deny the write,
the failure is logged to the console and nothing else happens.

In-memory points are trimmed to the same 24h window as new ones are appended, so
a long-lived tab does not grow without bound.

## Notes

* The telemetry listener answers before the history query does, so by the time
  history lands there are already newer live points in the arrays. `mergeHistory`
  puts the history in first and replays the live points on top — appending
  behind them would be rejected as out of order and the whole day would vanish.
* Errors have two homes: a toast for momentary ones (a failed save, a bad
  target) and the header status line for the lasting kind — a rules rejection
  turns it into `Access denied` with a red dot instead of leaving a page full of
  `--`. The toast carries the detail, naming the signed-in account and pointing
  at the allowlist; the status line is the part that stays.
* The status dot is green and pulsing while `lastSeen` is under 30s old, amber
  up to 5 minutes, then grey.
* `styles.css` is dark-only on purpose: this is a thing you look at next to a
  grill, often at night.
