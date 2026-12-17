# CLAUDE.md — setting up your own copy of this project

This repository is a **template**. Everything personal to the original owner
(Firebase project, email allowlist, board details) has been replaced by
placeholders written in `UPPER_SNAKE_CASE` that start with `YOUR_`. Your job,
Claude, is to help the person who now owns this copy fill every placeholder in,
in the order below, so the firmware, the dashboard and the security rules work
for *their* Firebase project and *their* hardware.

## Ground rules

- Ask the user for any value you cannot find yourself. Never invent an email,
  project id, secret or MAC address.
- Never commit `firmware/ToGrillDisplay/secrets.h` or `web/firebase-config.js`.
  Both are in `.gitignore`; keep them there. The Database Secret in
  `secrets.h` bypasses all security rules.
- Steps marked **(user)** need the user's own browser, Google account or USB
  cable. Explain exactly what to click or run, then wait for them to paste the
  result back.
- After everything is filled in, run the check at the end of this file.

## Placeholder list

| Placeholder | Where | What it is | How to get it |
| :--- | :--- | :--- | :--- |
| `YOUR_FIREBASE_PROJECT_ID` | `.firebaserc`, `README.md` (Live deployment) | The Firebase project id (not the display name) | Step 1. Shown in Firebase console → Project settings → General → *Project ID*, or `firebase projects:list` |
| `YOUR_DATABASE_REGION` | `README.md` (Live deployment) | Realtime Database region, e.g. `europe-west1`, `us-central1` | Step 1. Part of the database URL shown above the data tree |
| `YOUR_ALLOWED_EMAIL` | `database.rules.json` (5 places), `docs/firebase-setup.md`, `README.md` | The Google account email allowed to read the grill and change its target | Ask the user. For several users, see `docs/firebase-setup.md` → *Changing who is allowed in* |
| `YOUR_DEVICE_ID` | `README.md` (Live deployment) | The node name under `devices/` this ESP32 writes to | Optional. Default is `grill-01`; if the user picks another, set the same value in `secrets.h` (`DEVICE_ID`) and `web/firebase-config.js` (`window.defaultDeviceId`) |
| `YOUR_BOARD_MAC`, `YOUR_SERIAL_PORT`, `YOUR_DUMP_DATE`, `YOUR_BACKUP_SHA256` | `esp32-stock-firmware-4MB.README.md` | Notes about the user's own factory-firmware backup | Optional, step 6. Only if the user wants a backup before flashing |

Files created from examples (not committed):

| File | Copy from | Values to fill |
| :--- | :--- | :--- |
| `web/firebase-config.js` | `web/firebase-config.js.example` | `apiKey`, `authDomain`, `databaseURL`, `projectId`, `appId` from the Firebase web app config (step 2); optional `window.defaultDeviceId` |
| `firmware/ToGrillDisplay/secrets.h` | `firmware/ToGrillDisplay/secrets.h.example` | `FIREBASE_ENDPOINT` (database URL, no trailing slash), `FIREBASE_AUTH_TOKEN` (Database Secret, step 3), `DEVICE_ID`, optionally `WIFI_PORTAL_SSID` |

## Order of work

1. **Create the Firebase project (user).** Firebase console → Add project.
   Then Build → Realtime Database → Create database (note the region; start in
   locked mode). Then Build → Authentication → Sign-in method → Google → Enable.
   Ask the user for the project id and the database URL, and fill
   `YOUR_FIREBASE_PROJECT_ID` and `YOUR_DATABASE_REGION`.
   Details: `docs/firebase-setup.md` §1.
2. **Web app config (user).** Project settings → General → Your apps → Add app
   → Web. Have the user paste the `firebaseConfig` object; write it into
   `web/firebase-config.js`. Note: the example's `databaseURL` uses the old
   `firebaseio.com` form — use the exact URL the console shows.
   Details: `docs/firebase-setup.md` §2.
3. **Database Secret (user).** Project settings → Service accounts → Database
   secrets → Show (or Create). Have the user put it in `secrets.h` themselves
   if they prefer not to paste it into the chat. Details: §3.
4. **Allowlist.** Ask for the email(s) that may use the dashboard and replace
   `YOUR_ALLOWED_EMAIL` in `database.rules.json`. Keep the JSON valid
   (`python3 -c "import json;json.load(open('database.rules.json'))"`).
5. **Deploy (user runs, or you run if the CLI is logged in).**
   ```sh
   npm install -g firebase-tools
   firebase login
   firebase use YOUR_FIREBASE_PROJECT_ID
   firebase deploy --only database
   firebase deploy --only hosting
   ```
   If Google sign-in is rejected, add `YOUR_FIREBASE_PROJECT_ID.web.app` under
   Authentication → Settings → Authorized domains.
6. **Optional backup of the board's stock firmware (user, USB).** Find the
   serial port (`ls /dev/cu.usbserial-*` on macOS, `ls /dev/ttyUSB*` on Linux,
   Device Manager → Ports on Windows). Run
   `python3 -m esptool --port PORT read_flash 0x0 0x400000 esp32-stock-firmware-4MB.bin`;
   esptool prints the MAC. Fill the placeholders in
   `esp32-stock-firmware-4MB.README.md` (`shasum -a 256` / `sha256sum` for the hash).
   The `.bin` stays local (gitignored).
7. **Build and flash (user, USB).** Follow README → *Build & flash*; both
   flags there (`PartitionScheme=min_spiffs`, `UploadSpeed=115200`) are required.
8. **First boot.** Join the `WIFI_PORTAL_SSID` access point, pick the home
   Wi-Fi, then open `https://YOUR_FIREBASE_PROJECT_ID.web.app`, sign in with an
   allowlisted Google account, and confirm temperatures appear. Force-close
   the ToGrill phone app first: the controller accepts only one BLE client.
   Details: `docs/firebase-setup.md` §8.

## Final check

Run from the repo root; it should print nothing:

```sh
grep -rn "YOUR_" --exclude=CLAUDE.md --exclude='*.example' --exclude-dir=.git . | grep -v '^./esp32-stock-firmware'
```

(The `esp32-stock-firmware-4MB.README.md` placeholders may stay if the user
skipped the backup.) Also check that `git status` does not list `secrets.h` or
`firebase-config.js`.

## Reference

- `README.md` — hardware, BLE protocol summary, build, data flow.
- `docs/firebase-setup.md` — full console walkthrough, data model, rules, retention.
- `web/README.md` — dashboard configuration and behaviour.
- `ToGrill-BGN3520-BLE-protocol-spec.md` — byte-level BLE protocol notes.
