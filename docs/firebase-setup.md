# Firebase setup

This project uses Firebase (Spark / free plan) for two things:

- **Realtime Database** — the ESP32 pushes telemetry and reads back a target
  setpoint; the web dashboard in `web/` reads telemetry/history and writes the
  target.
- **Hosting** — serves the static `web/` dashboard (plain HTML/JS/CSS, no
  build step).

Cloud Functions are **not** used anywhere in this project, because the Spark
plan does not include Functions. See "Retention" below for how that affects
history pruning.

## 1. Create the Firebase project

1. Go to the [Firebase console](https://console.firebase.google.com/) and
   create a new project (or use an existing GCP project).
2. **Realtime Database**: Build → Realtime Database → Create Database. Pick a
   region (this cannot be changed later). Start in locked mode — the rules in
   `database.rules.json` (deployed later) replace the defaults.
   - Note the `databaseURL` shown in the console. It has the form:
     ```
     https://<project-id>-default-rtdb.<region>.firebasedatabase.app
     ```
     You'll need this for both the web config and the device firmware /
     `curl` commands below.
3. **Authentication**: Build → Authentication → Sign-in method → enable the
   **Google** provider.
4. **Authorized domains**: Authentication → Settings → Authorized domains →
   add your Hosting domain(s), e.g. `<project-id>.web.app` and
   `<project-id>.firebaseapp.com` (added automatically once you deploy
   Hosting, but worth checking), plus `localhost` for local testing (usually
   present by default).

## 2. Web app config (for the dashboard)

1. Project settings (gear icon) → General → "Your apps" → add a **Web app**
   (</> icon) if you haven't already.
2. Copy the `firebaseConfig` object shown there (apiKey, authDomain,
   databaseURL, projectId, etc.).
3. Paste it into `web/firebase-config.js` (owned by the web app, not created
   by this scaffolding — see note below). This file is git-ignored
   (see `.gitignore`) because it's per-project/per-environment; it is not a
   secret in the strict sense (Firebase web config is not confidential — it's
   protected by the Realtime Database rules and Auth, not by secrecy of the
   config), but keeping it out of git avoids committing a specific project's
   identifiers into a shared repo.

## 3. Database Secret (for the ESP32)

The ESP32 does not use Firebase Auth. It authenticates to the REST API with a
legacy **Database Secret**, passed as `?auth=<secret>` on every request. A
valid database secret **bypasses all security rules and validation** —
`database.rules.json` has no effect on device writes/reads, including the
`.validate` bound on `control/target`. The 0–300 range check only protects
writes made by authenticated web clients.

To get the secret:

1. Project settings → Service accounts → **Database secrets**.
2. This is a legacy feature; Firebase may hide it behind a "Show secret" /
   "Create secret" action, or require expanding a "Database secrets (legacy)"
   section. Click **Show** (or **Create secret** if none exists yet).
3. Copy the secret into the firmware's `secrets.h` (under `firmware/ToGrillDisplay/`)
   as:
   ```c
   #define FIREBASE_AUTH_TOKEN "paste-secret-here"
   ```
4. `firmware/ToGrillDisplay/secrets.h` is git-ignored
   — never commit the secret. Treat it like a root password: anyone with it
   has full read/write access to the entire database, unfiltered by rules.

## 4. CLI commands

Install and authenticate the Firebase CLI, then link and deploy:

```bash
# one-time install
npm install -g firebase-tools

# authenticate the CLI with your Google account
firebase login

# link this directory to your Firebase project (writes .firebaserc)
firebase use --add
# -> pick the project you created in step 1, give it an alias (e.g. "default")

# deploy only the database rules
firebase deploy --only database

# deploy only the hosting (static web/ dashboard)
firebase deploy --only hosting

# deploy everything configured in firebase.json
firebase deploy
```

`.firebaserc` in this repo ships with a placeholder project id
(`your-firebase-project-id`). `firebase use --add` overwrites it with your
real project id and alias — you do not need to hand-edit the file first.

**Check the deployed rules**: Firebase console → Realtime Database → Rules
tab, and confirm it matches `database.rules.json`. You can also run
`firebase database:get /` (with appropriate auth) or just read/write via the
console's Rules Playground to sanity-check behavior before pointing real
devices at it.

**Local testing**: run `firebase emulators:start` to bring up the Hosting
emulator (port 5000) and the Realtime Database emulator (port 9000) as
configured in `firebase.json`. Point a local copy of the dashboard's
`firebase-config.js` at the emulator (`connectDatabaseEmulator`) to test rules
and UI changes without touching production data.

## 5. Data model

```
devices/{deviceId}/
  telemetry/
    dev1/        { ch1, ch2, ch3 }        # grill controller; ch3 is the control channel
    dev2/        { ch1, ch2, ch3, ch4 }   # second thermometer
    timestamp    <epoch seconds>
  history/
    {epoch_seconds_as_string}/
      dev1: {ch1, ch2, ch3}
      dev2: {ch1, ch2, ch3, ch4}
      target
                                           # one entry per 10s, rolling 24h window
  control/
    target       <number, 0-300>
    updatedAt    <epoch seconds>
    updatedBy    <email string>
  status/
    online, lastSeen, rssi
```

### Why there is no `.indexOn` on `history`

`history`'s keys *are* the Unix-epoch-seconds timestamps, so the dashboard's 24h
range query is `orderByKey().startAt(String(cutoffEpoch))` — it orders and
filters by the **key itself**, not by a child property. RTDB keys are always
ordered; `.indexOn` exists for `orderByChild()` (a child field name) and
`orderByValue()` (`".value"`), neither of which this query uses. An
`".indexOn": ".key"` entry would be redundant at best and is not a documented
index target, so it is left out rather than risking a rejected rules deploy.

If a future query orders by a child field — say `history/{ts}/target` — add
`".indexOn": "target"` under `history` then.

## 6. Security rules shipped

`database.rules.json` (deployed, authoritative):

- Deny-all at the root (`.read`/`.write`: `false`), so nothing is accessible
  unless explicitly granted deeper in the tree.
- `devices/$deviceId`: `.read` requires a signed-in account **on the email
  allowlist** — the shipped file holds a single address,
  `auth.token.email === 'YOUR_ALLOWED_EMAIL'`. Replace it with your own, or see
  the multi-user form below. Bare `auth != null` would admit any Google account
  on the internet, which for a node that holds a physical control and a
  deletable history is not a defensible default.
- `devices/$deviceId/control/{target,updatedAt,updatedBy}`: each of the three
  fields has its own allowlisted `.write` plus a `.validate`:
  - `target`: must be a number, `0 <= target <= 300`.
  - `updatedAt`: must be a number.
  - `updatedBy`: must be a string.
  Rules are per-child by design (not one `.write` on the `control` node) so a
  client cannot sneak extra, unvalidated keys into `control` — RTDB evaluates
  write permission/validation independently per path, and a multi-field
  `update()` against `control/{target,updatedAt,updatedBy}` is still a single
  atomic write from the client's perspective.
- `telemetry`, `history` (besides its delete grant), and `status` have **no**
  `.write` grant anywhere under `$deviceId`, so they inherit the root's
  `.write: false` — clients cannot write them. They *are* covered by the
  `$deviceId`-level `.read`, so allowlisted dashboard users can read them. The device itself writes `telemetry`, `history`, and
  `status` using the Database Secret, which bypasses rules entirely (see
  section 3) — the rules file never needs to grant it write access.
- `history` carries no index (see section 5) and one narrow write grant:
  `history/$entry` accepts a write from an authenticated client **only when it
  deletes** (`!newData.exists()`). That is what lets the dashboard's fallback
  prune null out aged keys without ever being able to forge or alter a reading.

### Changing who is allowed in

This is the single-owner form that ships in `database.rules.json` — swap the
address for your own account, or use the multi-user map below. Signing in with
an account that is not listed produces `PERMISSION_DENIED`, which the dashboard
now reports on screen ("Access denied", naming the signed-in email) rather than
rendering an empty page.

```json
{
  "rules": {
    ".read": false,
    ".write": false,
    "devices": {
      "$deviceId": {
        ".read": "auth != null && auth.token.email === 'YOUR_ALLOWED_EMAIL'",
        "control": {
          "target": {
            ".write": "auth != null && auth.token.email === 'YOUR_ALLOWED_EMAIL'",
            ".validate": "newData.isNumber() && newData.val() >= 0 && newData.val() <= 300"
          },
          "updatedAt": {
            ".write": "auth != null && auth.token.email === 'YOUR_ALLOWED_EMAIL'",
            ".validate": "newData.isNumber()"
          },
          "updatedBy": {
            ".write": "auth != null && auth.token.email === 'YOUR_ALLOWED_EMAIL'",
            ".validate": "newData.isString()"
          }
        },
        "history": {
          "$entry": {
            ".write": "auth != null && auth.token.email === 'YOUR_ALLOWED_EMAIL' && !newData.exists()"
          }
        }
      }
    }
  }
}
```

For multiple allowed users, use an allowlist map instead of chained `||`:

```json
{
  "rules": {
    "devices": {
      "$deviceId": {
        ".read": "auth != null && root.child('allowlist').child(auth.uid).exists()"
      }
    }
  }
}
```

(This requires maintaining a separate `allowlist/{uid}: true` node, writable
only by you — out of scope for this scaffolding, but noted here in case the
project grows beyond one user.)

Note: Realtime Database rules are strict JSON — they do not support `//` or
`/* */` comments. If you paste the allowlist variant in, strip this
surrounding prose first and keep the file comment-free, or `firebase deploy
--only database` will fail to parse it.

## 7. Retention

History is pruned in two places, **not** by a Cloud Function:

1. **Primarily, the device.** History keys are snapped to a 10s grid, so the
   firmware can address aged keys without first asking the database which ones
   exist. Roughly every 10 minutes it nulls out, in a single `PATCH`, every grid
   key between the newest key it has already deleted and the current
   `now - 24h` cutoff. Because it tracks a cursor rather than a fixed span, a
   failed pass, a reboot or an hours-long outage is caught up on the following
   windows instead of orphaning keys.
2. **As a fallback, the web app** also prunes `history` entries older than 24h
   when it loads (capped at 500 keys per pass), covering anything the device
   never got to. This is why the rules carry the delete-only grant on
   `history/$entry`.

There is deliberately no scheduled Cloud Function doing this cleanup: the
**Spark (free) plan does not include Cloud Functions** at all (no scheduled
functions, no Pub/Sub-triggered functions — only Hosting, Realtime Database,
Firestore, Auth, and a few other products are available on Spark). Both
pruning paths above run on infrastructure that's free on Spark.

**If you later upgrade to Blaze** (pay-as-you-go), you could replace both
client-side prune paths with a single scheduled Cloud Function (e.g.
`functions.pubsub.schedule('every 1 hours').onRun(...)` using the Admin SDK,
which bypasses rules like the device's secret does) that deletes
`history` entries older than 24h across all devices server-side. That would
be more robust (works even if both the device and every open dashboard tab
are offline) and would let you tighten `database.rules.json` further since
clients would no longer need any retention-related access. This scaffolding
does not set that up, since it assumes Spark.

## 8. Verify it works

Replace `<db>` with your `databaseURL` host (e.g.
`your-project-default-rtdb.us-central1.firebasedatabase.app`), `<secret>`
with your Database Secret from section 3, and `grill-01` with your actual
device id.

Read a telemetry value:

```bash
curl "https://<db>/devices/grill-01/telemetry.json?auth=<secret>"
```

Write a target setpoint (same path/auth the device would use — this bypasses
rules, which is expected for the secret):

```bash
curl -X PATCH -d '{"target":25}' "https://<db>/devices/grill-01/control.json?auth=<secret>"
```

If you want to verify the *rules* (not just the secret path), sign in to the
deployed dashboard with Google and confirm: you can read `telemetry`/
`history`/`status`, you can write `control/target`, and a write attempt to
`telemetry` or `history` from the browser console is rejected (`PERMISSION_DENIED`).
