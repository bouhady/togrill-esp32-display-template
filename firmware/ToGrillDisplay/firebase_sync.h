// Firebase Realtime Database sync over plain REST.
//
// Averages every channel over a 10s window, then publishes the window and reads
// the remotely configured target back. One HTTP request per loop() call at
// most: a window needs four of them, spread over the following seconds, so the
// BLE polling never waits more than a single request.
//
// Channel map (the dashboard uses the same names):
//   dev1 = the grill controller -- ch1, ch2 food probes, ch3 the grill/ambient
//          channel, which is the one the target drives
//   dev2 = the second thermometer -- ch1..ch4 food probes
#pragma once

#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <math.h>
#include <time.h>

#include "google_root_ca.h"
#include "secrets.h"
#include "wifi_manager_helper.h"

namespace FirebaseSync {

static const uint32_t kWindowMs = 10000;     // averaging window
static const uint32_t kPruneMs = 600000;     // retention pass every 10 min
static const uint32_t kRetentionSec = 86400;  // keep 24h of history
static const int kGridSec = 10;  // history keys snap to this grid, see prune()
static const uint32_t kPruneSpanSec = 600;  // keys nulled per prune request
static const int kDev1Channels = 3;
static const int kDev2Channels = 4;

// --- window accumulators -----------------------------------------------------

struct Accum {
  double sum = 0;
  uint32_t n = 0;

  void add(float v) {
    if (isnan(v)) return;  // unplugged probe: no sample, not a zero
    sum += v;
    n++;
  }
  float average() const { return n ? (float)(sum / n) : NAN; }
  void reset() {
    sum = 0;
    n = 0;
  }
};

namespace detail {

enum Step { kIdle, kTelemetry, kStatus, kHistory, kTarget };

// BLE notifications arrive on the NimBLE host task while the window is closed
// from loop(), so the accumulators are touched from two tasks. The critical
// sections are a few float operations long.
inline portMUX_TYPE accumLock = portMUX_INITIALIZER_UNLOCKED;
inline Accum dev1[kDev1Channels];
inline Accum dev2[kDev2Channels];
inline float snap1[kDev1Channels];
inline float snap2[kDev2Channels];
inline uint32_t snapSec = 0;
inline float snapTarget = NAN;
inline Step step = kIdle;
inline uint32_t lastWindow = 0;
inline uint32_t lastPrune = 0;
inline uint32_t prunedThrough = 0;  // newest grid key proven deleted
inline uint32_t retryAfter = 0;
inline int fails = 0;
inline float remote = NAN;
inline bool remoteValid = false;

inline bool timeReady() { return time(nullptr) > 1700000000; }

inline void appendNum(String &json, const char *key, float value) {
  json += '"';
  json += key;
  json += "\":";
  if (isnan(value)) json += "null";  // null, so the chart leaves a gap
  else json += String(value, 1);
}

// Builds {"ch1":..,"chN":..} from an averaged snapshot.
inline String channelsJson(const float *values, int count) {
  String json = "{";
  for (int i = 0; i < count; i++) {
    char key[5];
    snprintf(key, sizeof(key), "ch%d", i + 1);
    if (i) json += ',';
    appendNum(json, key, values[i]);
  }
  json += '}';
  return json;
}

// One REST call. Blocks for the length of the request, hence one per loop pass.
// ponytail: worst case that is a TLS handshake plus an 8s timeout, which stalls
// draw() and the BLE polling (notifications still land and keep accumulating).
// Acceptable for a thermometer; move the sync to its own FreeRTOS task on the
// second core if the display stutter ever matters.
inline bool request(const char *method, const String &path, const String &body,
                    String *response) {
  static WiFiClientSecure tls;
  static bool tlsReady = false;
  if (!tlsReady) {
    // The Database Secret rides on every request and bypasses the rules, so the
    // endpoint is verified against Google's root -- an unvalidated session hands
    // that secret to whatever answered the connect. Time is already NTP-synced
    // by the time loop() gets here, which the notBefore/notAfter check needs.
    tls.setCACert(kGoogleRootCa);
    tlsReady = true;
  }

  HTTPClient http;
  String url = String(FIREBASE_ENDPOINT) + path + "?auth=" + FIREBASE_AUTH_TOKEN;
  http.setReuse(true);
  http.setTimeout(8000);
  http.setConnectTimeout(8000);
  if (!http.begin(tls, url)) return false;
  http.addHeader("Content-Type", "application/json");

  int code = http.sendRequest(method, (uint8_t *)body.c_str(), body.length());
  if (response && code > 0) *response = http.getString();
  http.end();

  if (code < 200 || code >= 300) {
    Serial.printf("firebase: %s %s -> %d\n", method, path.c_str(), code);
    return false;
  }
  return true;
}

inline String base() { return String("/devices/") + DEVICE_ID; }

// Averages the window, stamps it, and clears the accumulators for the next one.
inline void closeWindow(float target) {
  taskENTER_CRITICAL(&accumLock);
  for (int i = 0; i < kDev1Channels; i++) {
    snap1[i] = dev1[i].average();
    dev1[i].reset();
  }
  for (int i = 0; i < kDev2Channels; i++) {
    snap2[i] = dev2[i].average();
    dev2[i].reset();
  }
  taskEXIT_CRITICAL(&accumLock);
  snapSec = (uint32_t)time(nullptr);
  snapTarget = target;
}

// True when the window caught nothing at all -- no BLE link yet, or both units
// away. Publishing it would only write a row of nulls.
inline bool snapshotEmpty() {
  for (int i = 0; i < kDev1Channels; i++) {
    if (!isnan(snap1[i])) return false;
  }
  for (int i = 0; i < kDev2Channels; i++) {
    if (!isnan(snap2[i])) return false;
  }
  return true;
}

inline bool putTelemetry() {
  String body = "{\"dev1\":" + channelsJson(snap1, kDev1Channels) +
                ",\"dev2\":" + channelsJson(snap2, kDev2Channels) +
                ",\"timestamp\":" + String(snapSec) + "}";
  return request("PUT", base() + "/telemetry.json", body, nullptr);
}

inline bool patchStatus() {
  String body = "{\"online\":true,\"lastSeen\":" + String(snapSec) +
                ",\"rssi\":" + String(WifiHelper::rssi()) + "}";
  return request("PATCH", base() + "/status.json", body, nullptr);
}

// History keys snap to a 10s grid so prune() can address them without first
// asking the database which keys exist.
inline bool putHistory() {
  uint32_t key = (snapSec / kGridSec) * kGridSec;
  String body = "{\"dev1\":" + channelsJson(snap1, kDev1Channels) +
                ",\"dev2\":" + channelsJson(snap2, kDev2Channels) + ',';
  appendNum(body, "target", snapTarget);
  body += '}';
  return request("PUT", base() + "/history/" + String(key) + ".json", body, nullptr);
}

inline bool getTarget() {
  String response;
  if (!request("GET", base() + "/control/target.json", "", &response)) return false;
  response.trim();
  if (response.length() == 0 || response == "null") return true;  // not set yet
  float value = response.toFloat();
  // Same bounds the rules and the dashboard enforce, so a value the UI reports
  // as saved is never silently dropped here.
  if (value < 0 || value > 300) {
    Serial.printf("firebase: target %s out of range, ignored\n", response.c_str());
    return true;
  }
  if (!remoteValid || fabsf(value - remote) > 0.05f) {
    Serial.printf("firebase: target %.1f\n", value);
  }
  remote = value;
  remoteValid = true;
  return true;
}

// Nulls out grid keys that have aged past 24h, as a single PATCH. A cursor,
// not a fixed span: it deletes everything between the last key proven gone and
// the current cutoff, so a skipped pass, a reboot or an hours-long outage is
// caught up instead of leaving orphans behind. Keys the device never wrote are
// simply absent and cost nothing to null out.
inline bool prune() {
  uint32_t cutoff = ((uint32_t)time(nullptr) - kRetentionSec) / kGridSec * kGridSec;
  if (!prunedThrough) prunedThrough = cutoff - kPruneSpanSec;
  uint32_t from = prunedThrough + kGridSec;
  if (from > cutoff) return true;  // nothing has aged out yet

  // Cap the batch so one catch-up pass cannot build a huge request body.
  uint32_t to = from + kPruneSpanSec < cutoff ? from + kPruneSpanSec : cutoff;
  String body = "{";
  for (uint32_t key = from; key <= to; key += kGridSec) {
    if (body.length() > 1) body += ',';
    body += '"';
    body += String(key);
    body += "\":null";
  }
  body += '}';
  if (!request("PATCH", base() + "/history.json", body, nullptr)) return false;
  prunedThrough = to;
  return to >= cutoff;  // false while catching up, so the next window continues
}

}  // namespace detail

// --- public API --------------------------------------------------------------

inline void begin() {
  // UTC: the device publishes epoch seconds, the dashboard renders local time.
  configTime(0, 0, "pool.ntp.org", "time.google.com");
}

// Feed raw readings as they arrive. NaN means "no probe" and is skipped.
inline void sampleDev1(float ch1, float ch2, float ch3) {
  taskENTER_CRITICAL(&detail::accumLock);
  detail::dev1[0].add(ch1);
  detail::dev1[1].add(ch2);
  detail::dev1[2].add(ch3);
  taskEXIT_CRITICAL(&detail::accumLock);
}

inline void sampleDev2(const float *values, int count) {
  taskENTER_CRITICAL(&detail::accumLock);
  for (int i = 0; i < kDev2Channels && i < count; i++) detail::dev2[i].add(values[i]);
  taskEXIT_CRITICAL(&detail::accumLock);
}

// The target the dashboard holds, or NAN until one has been read.
inline bool haveTarget() { return detail::remoteValid; }
inline float target() { return detail::remote; }

// Call every loop pass. `localTarget` is what the controller is using right now
// and is what gets recorded alongside the history entry.
inline void loop(float localTarget) {
  using namespace detail;
  uint32_t now = millis();

  // Offline, the accumulators would keep growing and the first window after the
  // link returns would average half an hour of samples into one 10s history
  // key. Drop whatever piled up and start the next window from here.
  if (!WifiHelper::online() || !timeReady()) {
    taskENTER_CRITICAL(&accumLock);
    for (int i = 0; i < kDev1Channels; i++) dev1[i].reset();
    for (int i = 0; i < kDev2Channels; i++) dev2[i].reset();
    taskEXIT_CRITICAL(&accumLock);
    lastWindow = now;
    step = kIdle;  // a half-published window is abandoned, not resumed stale
    return;
  }

  if (retryAfter && (int32_t)(now - retryAfter) < 0) return;
  retryAfter = 0;

  if (step == kIdle) {
    if (now - lastWindow < kWindowMs) return;
    lastWindow = now;
    closeWindow(localTarget);
    if (snapshotEmpty()) return;  // nothing was read this window
    step = kTelemetry;
  }

  bool ok = true;
  switch (step) {
    case kTelemetry:
      ok = putTelemetry();
      if (ok) step = kStatus;
      break;
    case kStatus:
      ok = patchStatus();
      if (ok) step = kHistory;
      break;
    case kHistory:
      ok = putHistory();
      if (ok) step = kTarget;
      break;
    case kTarget:
      ok = getTarget();
      if (ok) {
        step = kIdle;
        fails = 0;
        // The stamp only moves on success, so a failed pass is retried with the
        // next window instead of leaving that span of keys behind forever.
        if (now - lastPrune >= kPruneMs && prune()) lastPrune = now;
      }
      break;
    default:
      step = kIdle;
      break;
  }

  if (!ok) {
    // Drop the window and back off: 2s, 4s, 8s ... capped at a minute. The BLE
    // side keeps running regardless.
    if (fails < 6) fails++;
    retryAfter = now + (2000u << (fails - 1));
    if (retryAfter - now > 60000u) retryAfter = now + 60000u;
    step = kIdle;
  }
}

}  // namespace FirebaseSync
