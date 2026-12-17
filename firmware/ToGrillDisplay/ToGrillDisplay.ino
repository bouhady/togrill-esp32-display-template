// ToGrill BGN 3520 -> onboard 0.96" SSD1306 OLED.
// Scans for the grill controller over BLE, subscribes to 0xCEE2, polls probe
// temperatures and device status, and renders them on the display.
//
// Wire format (verified against elupus/togrill-bluetooth services.py):
//   55 AA <len:2 BE> <payload...> <xor of all preceding bytes>
// where len counts the payload only. The spec document calls the checksum an
// 8-bit sum; it is actually XOR -- its own example packet proves it.
#include <NimBLEDevice.h>
#include <U8g2lib.h>
#include <Wire.h>
#include <assert.h>
#include <math.h>

#include "firebase_sync.h"
#include "wifi_manager_helper.h"

// OLED on the generic ESP32+CH340C board: SSD1306 at 0x3C on the default I2C pins.
U8G2_SSD1306_128X64_NONAME_F_HW_I2C u8g2(U8G2_R0, U8X8_PIN_NONE);

static const NimBLEUUID kServiceUuid((uint16_t)0xCEE0);
static const NimBLEUUID kWriteUuid((uint16_t)0xCEE1);
static const NimBLEUUID kNotifyUuid((uint16_t)0xCEE2);

static const uint32_t kTempPollMs = 2000;
static const uint32_t kStatusPollMs = 30000;
// Setpoints change whenever someone touches the controller's own buttons, so
// re-read them on a short cycle: one probe per tick, round-robin.
static const uint32_t kSetpointPollMs = 2000;
static const uint32_t kStaleMs = 10000;   // no frames for this long => show stale
static const uint32_t kAlarmShowMs = 60000;
static const uint32_t kPageMs = 3000;  // probe carousel dwell time
// Grill/ambient setpoint written once per connection. The ambient channel takes
// a min/max range rather than a single target, so this becomes its minimum.
// ponytail: compile-time constant; set it to NAN to stop writing anything.
static const float kGrillTargetC = 20.0f;
// A 0xA1 payload from a BGN 3520 carries 7 values: probes first, ambient last.
static const int kMaxTemps = 8;
// Second controller of the same family (AT-02 / AT-20, see bouhady/at-20-wifi):
// same 0xCEE0 service and framing. Temperatures only -- no status, no setpoints.
static const uint32_t kAuxRetryMs = 8000;
// Either unit can be switched on after boot or walk out of range, so a scan
// pass repeats while anything is missing instead of only at startup.
static const uint32_t kRescanMs = 5000;
static const uint32_t kScanMs = 3000;

// Payload types.
enum : uint8_t {
  kTypeStatus = 0xA0,
  kTypeTemps = 0xA1,
  kTypeProbeMsg = 0xA5,
  kTypeSetpoint = 0xA8,
};

static const int kMaxSetpoints = 3;  // probe 0 (grill/ambient) + probes 1..2

// Per-probe alarm configuration read back with an 0xA8 write.
struct Setpoint {
  bool valid = false;
  uint8_t alarmType = 0xFF;  // 0 = min/max range, 1 = single target
  float t1 = NAN, t2 = NAN;  // target (type 1) or min/max (type 0)
  uint16_t timerSec = 0;
};

struct State {
  float temps[kMaxTemps];  // NAN = probe disconnected / not reported
  int tempCount = 0;
  bool haveStatus = false;
  uint8_t battery = 0;
  uint8_t versionMajor = 0, versionMinor = 0;
  uint8_t probeCount = 0;
  bool ambient = false;
  uint32_t lastFrameMs = 0;
  uint8_t alarmProbe = 0, alarmMessage = 0;
  uint32_t alarmMs = 0;
  Setpoint setpoints[kMaxSetpoints];
  int rssi = -127;
};

// One carousel cell: a probe of either unit. "P" is the grill controller,
// "A" the second unit, which reports no setpoints. Declared up here because the
// Arduino preprocessor puts its generated prototypes above the first function.
struct Cell {
  char tag;
  int index;
  float value, target;
};

// The second unit. Its address is remembered after the first sighting so a
// reconnect needs no scan -- a scan would stall the primary's polling for 5s.
struct Aux {
  NimBLEClient *client = nullptr;
  NimBLERemoteCharacteristic *tx = nullptr;
  NimBLEAddress address;
  bool known = false;
  int fails = 0;  // consecutive reconnects by address; too many => rediscover
  float temps[kMaxTemps];
  int tempCount = 0;
  uint32_t lastFrameMs = 0;
};

static State state;
static Aux aux;
static NimBLEClient *client = nullptr;
static NimBLERemoteCharacteristic *txChar = nullptr;
static char statusLine[24] = "starting";
// The last target this sketch successfully wrote to the controller. NAN means
// nothing has been written on this link, so there is nothing truthful to
// publish and nothing to compare a new remote value against.
static float writtenTarget = NAN;

static bool auxLinked() { return aux.client && aux.client->isConnected(); }

// --- framing -----------------------------------------------------------------

// Wraps payload into a frame. Returns total frame length, 0 if it won't fit.
static size_t wrapFrame(const uint8_t *payload, size_t len, uint8_t *out, size_t outCap) {
  if (len + 5 > outCap) return 0;
  out[0] = 0x55;
  out[1] = 0xAA;
  out[2] = (uint8_t)(len >> 8);
  out[3] = (uint8_t)(len & 0xFF);
  memcpy(out + 4, payload, len);
  uint8_t checksum = 0;
  for (size_t i = 0; i < len + 4; i++) checksum ^= out[i];
  out[len + 4] = checksum;
  return len + 5;
}

// Returns payload pointer/length inside a received frame, or nullptr if invalid.
static const uint8_t *unwrapFrame(const uint8_t *data, size_t len, size_t *payloadLen) {
  if (len < 5 || data[0] != 0x55 || data[1] != 0xAA) return nullptr;
  size_t declared = ((size_t)data[2] << 8) | data[3];
  if (declared + 5 != len) return nullptr;
  uint8_t checksum = 0;
  for (size_t i = 0; i < len - 1; i++) checksum ^= data[i];
  if (checksum != data[len - 1]) return nullptr;
  *payloadLen = declared;
  return data + 4;
}

static bool writeTo(NimBLERemoteCharacteristic *ch, const uint8_t *payload, size_t len) {
  if (!ch) return false;
  uint8_t frame[32];
  size_t n = wrapFrame(payload, len, frame, sizeof(frame));
  if (!n) return false;
  return ch->writeValue(frame, n, false);
}

static bool writePayload(const uint8_t *payload, size_t len) {
  return writeTo(txChar, payload, len);
}

// Requests are writes to 0xCEE1 that make the device notify the matching type.
static bool requestTemps(NimBLERemoteCharacteristic *ch) {
  const uint8_t req[] = {kTypeTemps, 0x00};
  return writeTo(ch, req, sizeof(req));
}

static bool requestTemps() { return requestTemps(txChar); }

static bool requestStatus() {
  const uint8_t req[] = {kTypeStatus, 0x00, 0x00};
  return writePayload(req, sizeof(req));
}

// Sets the grill/ambient min/max range (0xA3 subtype 0x00). The ambient channel
// has no single-target mode -- Home Assistant exposes min/max for it too.
static bool writeGrillRange(float minC, float maxC) {
  uint16_t lo = isnan(minC) ? 0xFFFF : (uint16_t)lroundf(minC * 10.0f);
  uint16_t hi = isnan(maxC) ? 0xFFFF : (uint16_t)lroundf(maxC * 10.0f);
  const uint8_t req[] = {0xA3,          0x00,          0x00,        (uint8_t)(lo >> 8),
                         (uint8_t)lo,   (uint8_t)(hi >> 8), (uint8_t)hi};
  return writePayload(req, sizeof(req));
}

// Reads back a probe's alarm config. Probe 0 is the grill/ambient channel.
// Same call the Home Assistant integration uses to populate its target numbers.
static bool requestSetpoint(uint8_t probe) {
  const uint8_t req[] = {kTypeSetpoint, probe, 0x00};
  return writePayload(req, sizeof(req));
}

// --- decoding ----------------------------------------------------------------

static float decodeTemp(uint16_t raw) {
  if (raw == 0xFFFF || raw == 0x0FFF) return NAN;  // disconnected probe
  if (raw > 32768) return (float)(raw - 32768) / 10.0f;  // high bit = flag, not magnitude
  return (float)raw / 10.0f;
}

// Fills out[] from an 0xA1 payload. Returns how many values it carried.
static int decodeTemps(const uint8_t *p, size_t len, float *out) {
  int count = 0;
  for (size_t i = 1; i + 1 < len && count < kMaxTemps; i += 2) {
    out[count++] = decodeTemp((uint16_t)(p[i] << 8) | p[i + 1]);
  }
  return count;
}

static void printTemps(const char *tag, const float *temps, int count) {
  Serial.print(tag);
  for (int i = 0; i < count; i++) {
    if (isnan(temps[i])) Serial.print(" --");
    else Serial.printf(" %.1f", temps[i]);
  }
  Serial.println();
}

static void handlePayload(const uint8_t *p, size_t len) {
  state.lastFrameMs = millis();
  switch (p[0]) {
    case kTypeTemps: {
      state.tempCount = decodeTemps(p, len, state.temps);
      printTemps("  temps:", state.temps, state.tempCount);
      // dev1 for the cloud: the two food probes plus the grill/ambient channel,
      // which is the last value the controller reports.
      if (state.tempCount > 0) {
        // ch3 is the ambient channel only when there is a value beyond the
        // probes to take it from, otherwise ch1 would be published twice.
        float ambient =
            (state.ambient && state.tempCount > 1) ? state.temps[state.tempCount - 1] : NAN;
        FirebaseSync::sampleDev1(state.temps[0], state.tempCount > 1 ? state.temps[1] : NAN,
                                 ambient);
      }
      break;
    }
    case kTypeStatus: {
      if (len < 6) break;
      state.battery = p[1];
      state.versionMajor = p[2];
      state.versionMinor = p[3];
      state.probeCount = (p[5] >> 4) & 0x7;
      state.ambient = (p[5] >> 7) != 0;
      state.haveStatus = true;
      Serial.printf("  status: batt %u%% v%u.%u probes %u ambient %d\n", state.battery,
                    state.versionMajor, state.versionMinor, state.probeCount,
                    (int)state.ambient);
      break;
    }
    case kTypeSetpoint: {
      if (len < 13 || p[1] >= kMaxSetpoints) break;
      Setpoint &sp = state.setpoints[p[1]];
      sp.alarmType = p[2];
      sp.t1 = decodeTemp((uint16_t)(p[3] << 8) | p[4]);
      sp.t2 = decodeTemp((uint16_t)(p[5] << 8) | p[6]);
      sp.timerSec = (uint16_t)(p[11] << 8) | p[12];
      sp.valid = true;
      Serial.printf("  setpoint probe %u type %u t1 %.1f t2 %.1f timer %us\n", p[1],
                    sp.alarmType, sp.t1, sp.t2, sp.timerSec);
      break;
    }
    case kTypeProbeMsg: {
      if (len < 3) break;
      state.alarmProbe = p[1];
      state.alarmMessage = p[2];
      state.alarmMs = millis();
      break;
    }
    case 0xA3:
      // Ack for a config write: second byte is 0 on failure.
      Serial.printf("  write ack: %s\n", (len > 1 && p[1] == 0) ? "FAILED" : "ok");
      break;
    default:
      break;  // other types (A7 acks, 0xAA) are not displayed
  }
}

static void onNotify(NimBLERemoteCharacteristic *, uint8_t *data, size_t len, bool) {
  Serial.print("rx:");
  for (size_t i = 0; i < len; i++) Serial.printf(" %02X", data[i]);
  Serial.println();

  size_t payloadLen = 0;
  const uint8_t *payload = unwrapFrame(data, len, &payloadLen);
  if (!payload || payloadLen < 1) {
    Serial.println("  bad frame (header/length/checksum)");
    return;
  }
  handlePayload(payload, payloadLen);
}

// The second unit answers the same frames; only its temperatures are used.
static void onAuxNotify(NimBLERemoteCharacteristic *, uint8_t *data, size_t len, bool) {
  size_t payloadLen = 0;
  const uint8_t *payload = unwrapFrame(data, len, &payloadLen);
  if (!payload || payloadLen < 1) return;
  aux.lastFrameMs = millis();
  if (payload[0] != kTypeTemps) return;
  aux.tempCount = decodeTemps(payload, payloadLen, aux.temps);
  printTemps("  aux temps:", aux.temps, aux.tempCount);
  FirebaseSync::sampleDev2(aux.temps, aux.tempCount);  // dev2 ch1..ch4
}

// --- display -----------------------------------------------------------------

static const char *alarmText(uint8_t message) {
  switch (message) {
    case 0: return "ack";
    case 1: return "low battery";
    case 2: return "device hot";
    case 3: return "below min";
    case 4: return "above max";
    case 5: return "ALARM";
    case 6: return "probe off";
    case 7: return "ignition fail";
    case 8: return "ambient low";
    case 9: return "ambient hot";
    case 10: return "cool down";
    case 12: return "timer alarm";
    default: return "msg?";
  }
}

// 128x64 layout:
//   y  0..12  status bar: signal bars, link state, battery icon
//   y 14..42  hero: grill/ambient reading (18px digits) + its target
//   y 43..52  carousel: one food probe at a time, with page dots
//   y 53..63  progress bar for the grill toward its target

static void drawRight(const char *text, int xRight, int y) {
  u8g2.drawStr(xRight - u8g2.getStrWidth(text), y, text);
}

static void drawCentered(const char *text, int y) {
  u8g2.drawStr(64 - u8g2.getStrWidth(text) / 2, y, text);
}

// --- icons (hand drawn: a glyph font would cost far more flash) ---

static void drawBatteryIcon(int x, int y, uint8_t pct, bool valid) {
  u8g2.drawFrame(x, y, 15, 8);
  u8g2.drawBox(x + 15, y + 2, 2, 4);  // terminal nub
  if (!valid) {
    u8g2.drawLine(x + 2, y + 6, x + 12, y + 1);
    return;
  }
  int w = (pct > 100 ? 100 : pct) * 13 / 100;
  if (w > 0) u8g2.drawBox(x + 1, y + 1, w, 6);
}

// Four ascending bars, filled by RSSI. Empty outlines when there is no link.
static void drawSignalIcon(int x, int baseline, int rssi, bool linked) {
  int bars = 0;
  if (linked) bars = rssi > -55 ? 4 : rssi > -67 ? 3 : rssi > -78 ? 2 : 1;
  for (int i = 0; i < 4; i++) {
    int h = 2 + i * 2;
    if (i < bars) u8g2.drawBox(x + i * 3, baseline - h, 2, h);
    else u8g2.drawFrame(x + i * 3, baseline - h, 2, h);
  }
}

static void drawThermometerIcon(int x, int y) {
  u8g2.drawFrame(x + 1, y, 5, 13);
  u8g2.drawDisc(x + 3, y + 16, 3);
  u8g2.drawBox(x + 2, y + 6, 3, 8);  // mercury column
}

static void drawTargetIcon(int x, int y) {
  u8g2.drawCircle(x, y, 4);
  u8g2.drawCircle(x, y, 1);
  u8g2.drawHLine(x - 6, y, 2);
  u8g2.drawHLine(x + 5, y, 2);
  u8g2.drawVLine(x, y - 6, 2);
  u8g2.drawVLine(x, y + 5, 2);
}

// The page counter lives up here: the carousel row now holds two probes and has
// no space left for dots.
static void drawStatusBar(bool linked, int page, int pages) {
  char text[20];
  drawSignalIcon(2, 11, state.rssi, linked);
  u8g2.setFont(u8g2_font_5x7_tr);
  // "+A" marks a live link to the second unit.
  const char *auxMark = auxLinked() ? " +A" : "";
  if (linked) {
    uint32_t idle = millis() - state.lastFrameMs;
    snprintf(text, sizeof(text), "%s%s",
             (state.lastFrameMs && idle > kStaleMs) ? "STALE" : "LIVE", auxMark);
  } else {
    snprintf(text, sizeof(text), "%s%s", statusLine, auxMark);
  }
  u8g2.drawStr(17, 9, text);

  // Right of the status text, not at a fixed column: "not found +A" is long
  // enough to run straight through a fixed counter.
  int counterX = 17 + u8g2.getStrWidth(text) + 5;
  if (pages > 1 && counterX + 20 < 106) {
    snprintf(text, sizeof(text), "%d/%d", page + 1, pages);
    u8g2.drawStr(counterX, 9, text);
  }

  bool haveBattery = linked && state.haveStatus;
  drawBatteryIcon(109, 2, state.battery, haveBattery);
  if (haveBattery) {
    snprintf(text, sizeof(text), "%u%%", state.battery);
    drawRight(text, 106, 9);
  }
  u8g2.drawHLine(0, 12, 128);
}

// Big primary reading. logisoso18_tn carries digits, '.' and '-' -- all we need.
static void drawHero(const char *label, float value, float target) {
  char buf[12];
  drawThermometerIcon(1, 20);
  u8g2.setFont(u8g2_font_5x7_tr);
  u8g2.drawStr(11, 22, label);

  if (isnan(value)) {
    u8g2.setFont(u8g2_font_helvB14_tr);
    u8g2.drawStr(11, 41, "--");
  } else {
    u8g2.setFont(u8g2_font_logisoso18_tn);
    snprintf(buf, sizeof(buf), "%.1f", value);
    u8g2.drawStr(10, 41, buf);
    int x = 15 + u8g2.getStrWidth(buf);  // gap so the unit never touches the digits
    u8g2.drawCircle(x, 28, 1);           // degree mark
    u8g2.setFont(u8g2_font_helvB08_tr);
    u8g2.drawStr(x + 4, 33, "C");
  }

  drawTargetIcon(112, 23);
  u8g2.setFont(u8g2_font_6x10_tr);
  if (isnan(target)) snprintf(buf, sizeof(buf), "--");
  else snprintf(buf, sizeof(buf), "%.0fC", target);
  drawRight(buf, 126, 41);  // sits under the target icon
}

// Pages of the second unit: its payload carries the same 7 slots as the grill,
// so trailing unplugged channels are trimmed instead of shown as empty pages.
// A link that stays up but stops notifying must not leave a frozen reading on
// glass, so stale values drop their pages instead of aging silently.
static int auxPages() {
  if (!auxLinked() || millis() - aux.lastFrameMs >= kStaleMs) return 0;
  int pages = 0;
  for (int i = 0; i < aux.tempCount; i++) {
    if (!isnan(aux.temps[i])) pages = i + 1;
  }
  return pages;
}

static int collectCells(Cell *cells, int probes, int auxProbes) {
  int n = 0;
  for (int i = 0; i < probes; i++) {
    float target = NAN;
    if (i + 1 < kMaxSetpoints) {
      const Setpoint &sp = state.setpoints[i + 1];
      if (sp.valid) target = !isnan(sp.t1) ? sp.t1 : sp.t2;
    }
    cells[n++] = {'P', i + 1, state.temps[i], target};
  }
  for (int i = 0; i < auxProbes; i++) {
    cells[n++] = {'A', i + 1, aux.temps[i], NAN};
  }
  return n;
}

// Half a row, so 5x7 glyphs: ~12 characters before the columns collide.
static void drawCell(const Cell &c, int x) {
  char line[16];
  if (isnan(c.value)) snprintf(line, sizeof(line), "%c%d X", c.tag, c.index);
  else if (isnan(c.target)) snprintf(line, sizeof(line), "%c%d %.1fC", c.tag, c.index, c.value);
  else snprintf(line, sizeof(line), "%c%d %.1f>%.0f", c.tag, c.index, c.value, c.target);
  u8g2.drawStr(x, 50, line);
}

// Two probes per page, side by side, swapped on a timer.
static void drawCarousel(const Cell *cells, int count, int page) {
  u8g2.setFont(u8g2_font_5x7_tr);
  drawCell(cells[page * 2], 2);
  if (page * 2 + 1 < count) drawCell(cells[page * 2 + 1], 66);
}

// Text sits above the bar, never inside it. Knocking 5x7 glyphs out of a filled
// bar looked fine in a buffer dump and unreadable on glass.
static void drawBar(float value, float target) {
  char label[24];
  u8g2.setFont(u8g2_font_5x7_tr);
  if (isnan(target)) {
    snprintf(label, sizeof(label), "no grill target");
  } else if (isnan(value)) {
    snprintf(label, sizeof(label), "TGT %.1fC", target);
  } else {
    snprintf(label, sizeof(label), "TGT %.1fC", target);
    char delta[12];
    snprintf(delta, sizeof(delta), "%+.1fC", value - target);
    drawRight(delta, 126, 58);
  }
  u8g2.drawStr(2, 58, label);

  float frac = (isnan(value) || isnan(target) || target <= 0) ? 0 : value / target;
  if (frac < 0) frac = 0;
  if (frac > 1) frac = 1;
  u8g2.drawFrame(0, 60, 128, 4);
  int w = (int)(126 * frac);
  if (w > 0) u8g2.drawBox(1, 61, w, 2);
}

// Dumps the framebuffer as ASCII once per boot. Only way to check the layout
// without a camera pointed at the OLED. ponytail: one-shot, no flag to forget.
static void dumpFrameOnce() {
  // Waits a few frames so the dump shows a settled screen, not a half-filled one.
  static int calls = 0;
  if (++calls != 20) return;
  const uint8_t *buf = u8g2.getBufferPtr();
  Serial.println("--- frame ---");
  for (int y = 0; y < 64; y++) {
    char row[130];
    for (int x = 0; x < 128; x++) {
      uint8_t bits = buf[(y / 8) * 128 + x];
      row[x] = (bits & (1 << (y % 8))) ? '#' : '.';
    }
    row[128] = 0;
    Serial.println(row);
  }
}

static void draw() {
  char line[32];
  bool linked = client && client->isConnected();
  uint32_t now = millis();

  u8g2.clearBuffer();

  // Probes occupy temps[0..probe_count-1]; ambient is always the last value
  // (same mapping as the Home Assistant togrill integration).
  int auxProbes = auxPages();
  int probes = 0;
  float ambient = NAN;
  if (linked && state.tempCount > 0) {
    probes = state.probeCount;
    if (!state.haveStatus || probes <= 0 || probes > state.tempCount) {
      probes = state.tempCount;  // no status yet: treat everything as a probe
    }
    if (state.ambient) ambient = state.temps[state.tempCount - 1];
  }

  // Carousel over the food probes of both units, two per page.
  Cell cells[2 * kMaxTemps];
  int cellCount = collectCells(cells, probes, auxProbes);
  int pages = (cellCount + 1) / 2;
  static int page = 0;
  static uint32_t lastPage = 0;
  if (pages > 0 && now - lastPage >= kPageMs) {
    lastPage = now;
    page = (page + 1) % pages;
  }
  if (pages == 0 || page >= pages) page = 0;

  drawStatusBar(linked, page, pages);

  if (cellCount == 0) {
    u8g2.setFont(u8g2_font_helvB12_tr);
    drawCentered(linked ? "no data" : "searching", 38);
    u8g2.setFont(u8g2_font_6x10_tr);
    drawCentered(statusLine, 58);
    u8g2.sendBuffer();
    return;
  }

  // Setpoint 0 is the grill/ambient channel. Take whichever bound the
  // controller holds, whatever subtype it used -- setting a target on the unit
  // itself stores subtypes beyond the documented 0 and 1.
  float grillTarget = NAN;
  const Setpoint &grill = state.setpoints[0];
  if (grill.valid) grillTarget = !isnan(grill.t1) ? grill.t1 : grill.t2;

  drawHero("GRILL", ambient, grillTarget);
  drawCarousel(cells, cellCount, page);

  if (state.alarmMs && now - state.alarmMs < kAlarmShowMs) {
    snprintf(line, sizeof(line), "P%u %s", state.alarmProbe, alarmText(state.alarmMessage));
    u8g2.drawBox(0, 53, 128, 11);
    u8g2.setDrawColor(0);
    u8g2.setFont(u8g2_font_6x10_tr);
    drawCentered(line, 61);
    u8g2.setDrawColor(1);
  } else {
    drawBar(ambient, grillTarget);
  }
  u8g2.sendBuffer();
  dumpFrameOnce();
}

static void setStatus(const char *text) {
  snprintf(statusLine, sizeof(statusLine), "%s", text);
  Serial.println(text);
  draw();
}

// --- BLE ---------------------------------------------------------------------

// Connects *slot to `address`, opens 0xCEE0 and subscribes `cb` to 0xCEE2.
// Returns the 0xCEE1 write characteristic, or nullptr with the link closed.
static NimBLERemoteCharacteristic *openLink(NimBLEClient **slot, const NimBLEAddress &address,
                                           uint32_t timeoutMs,
                                           NimBLERemoteCharacteristic::notify_callback cb) {
  if (!*slot) {
    *slot = NimBLEDevice::createClient();
    (*slot)->setConnectTimeout(timeoutMs);
  }
  NimBLEClient *c = *slot;
  if (!c->connect(address)) return nullptr;

  NimBLERemoteService *service = c->getService(kServiceUuid);
  NimBLERemoteCharacteristic *rx = service ? service->getCharacteristic(kNotifyUuid) : nullptr;
  NimBLERemoteCharacteristic *tx = service ? service->getCharacteristic(kWriteUuid) : nullptr;
  // Notifications must be enabled before any write, or the device stays silent.
  if (!rx || !tx || !rx->subscribe(true, cb)) {
    c->disconnect();
    return nullptr;
  }
  return tx;
}

static bool connectTo(const NimBLEAddress &address) {
  txChar = openLink(&client, address, 10 * 1000, onNotify);
  if (!txChar) return false;
  writtenTarget = NAN;  // new link: re-assert the target, the unit may have reset

  requestStatus();
  delay(100);
  requestTemps();
  for (uint8_t probe = 0; probe < kMaxSetpoints; probe++) {
    delay(100);
    requestSetpoint(probe);
  }
  return true;
}

// A short connect timeout: a missing second unit must not stall the primary's
// 2s polling for long.
static bool connectAux() {
  if (!aux.known) return false;
  aux.tx = openLink(&aux.client, aux.address, 4 * 1000, onAuxNotify);
  if (!aux.tx) {
    // Three misses and the address is treated as gone, so the next scan pass
    // rediscovers it -- the unit may have come back with a different address.
    if (++aux.fails >= 3) {
      aux.known = false;
      aux.fails = 0;
      Serial.println("aux address dropped, will rescan");
    } else {
      Serial.println("aux connect failed");
    }
    return false;
  }
  aux.fails = 0;
  Serial.println("aux connected");
  requestTemps(aux.tx);
  return true;
}

// One scan pass classifies every 0xCEE0 device it sees and connects whichever
// unit is currently missing. The AT-02/AT-20 units advertise their own name;
// the BGN 3520 advertises as "FC2", so it is matched on the service UUID.
static void scanLinks() {
  bool wantPrimary = !client || !client->isConnected();
  if (wantPrimary) setStatus("scanning");

  NimBLEScan *scan = NimBLEDevice::getScan();
  scan->setActiveScan(true);
  NimBLEScanResults results = scan->getResults(kScanMs, false);

  bool primaryFound = false;
  NimBLEAddress primary;
  for (int i = 0; i < results.getCount(); i++) {
    const NimBLEAdvertisedDevice *device = results.getDevice(i);
    std::string name = device->getName();
    bool family = device->isAdvertisingService(kServiceUuid) ||
                  name.find("BGN") != std::string::npos ||
                  name.find("ToGrill") != std::string::npos ||
                  name.find("Grill") != std::string::npos ||
                  name.rfind("AT-", 0) == 0;
    if (!family) continue;

    Serial.printf("found %s (%s) rssi %d\n", name.c_str(),
                  device->getAddress().toString().c_str(), device->getRSSI());
    // Same family, so split on the name: "AT-*" is the second unit, the rest is
    // the grill controller that owns the hero reading and the setpoints.
    if (name.rfind("AT-", 0) == 0) {
      if (!auxLinked()) {
        aux.address = device->getAddress();  // refreshed in case it changed
        aux.known = true;
        aux.fails = 0;
      }
    } else if (!primaryFound) {
      primaryFound = true;
      primary = device->getAddress();
    }
  }
  scan->clearResults();  // addresses are copies, so the results can go now

  if (aux.known && !auxLinked()) connectAux();

  if (!wantPrimary) return;  // the grill is already up; this pass was for the aux
  if (!primaryFound) {
    setStatus("not found");
    return;
  }
  setStatus("connecting");
  setStatus(connectTo(primary) ? "connected" : "connect fail");
}

// --- grill target ------------------------------------------------------------

// The dashboard owns the grill target; kGrillTargetC is only what runs before
// Wi-Fi and Firebase have produced a value. The write goes out when the value
// changes, so touching the buttons on the controller itself is not fought over
// on every poll -- the next dashboard change wins. A fresh BLE link clears
// writtenTarget, so a controller that was power-cycled gets the target again.
static void applyTarget() {
  if (!txChar) return;  // no grill link: nothing to write to
  // With Wi-Fi up, wait for the dashboard's value instead of stamping the
  // compile-time default over it for the few seconds before Firebase answers.
  float want = FirebaseSync::haveTarget() ? FirebaseSync::target()
                                          : (WifiHelper::online() ? NAN : kGrillTargetC);
  if (isnan(want)) return;
  if (!isnan(writtenTarget) && fabsf(want - writtenTarget) < 0.05f) return;

  Serial.printf("setting grill minimum to %.1fC\n", want);
  if (writeGrillRange(want, NAN)) writtenTarget = want;
}

// --- self-check --------------------------------------------------------------

static void selfCheck() {
  // The one known-good packet from the protocol spec: A6 01 FF wrapped.
  const uint8_t payload[] = {0xA6, 0x01, 0xFF};
  const uint8_t expected[] = {0x55, 0xAA, 0x00, 0x03, 0xA6, 0x01, 0xFF, 0xA4};
  uint8_t frame[16];
  size_t n = wrapFrame(payload, sizeof(payload), frame, sizeof(frame));
  assert(n == sizeof(expected));
  assert(memcmp(frame, expected, n) == 0);

  size_t len = 0;
  const uint8_t *back = unwrapFrame(expected, sizeof(expected), &len);
  assert(back && len == 3 && back[0] == 0xA6);

  uint8_t corrupt[sizeof(expected)];
  memcpy(corrupt, expected, sizeof(expected));
  corrupt[sizeof(corrupt) - 1] ^= 0x01;
  assert(unwrapFrame(corrupt, sizeof(corrupt), &len) == nullptr);

  // A real AT-02 temperature frame (from bouhady/at-20-wifi): 7 values, one
  // probe plugged in. Proves the second unit decodes on the same path.
  const uint8_t auxFrame[] = {0x55, 0xAA, 0x00, 0x0F, 0xA1, 0xFF, 0xFF, 0x00, 0xFD, 0xFF,
                              0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xAC};
  const uint8_t *auxPayload = unwrapFrame(auxFrame, sizeof(auxFrame), &len);
  assert(auxPayload && len == 15 && auxPayload[0] == kTypeTemps);
  float auxTemps[kMaxTemps];
  assert(decodeTemps(auxPayload, len, auxTemps) == 7);
  assert(isnan(auxTemps[0]) && fabs(auxTemps[1] - 25.3f) < 0.01f);

  assert(fabs(decodeTemp(245) - 24.5f) < 0.01f);
  assert(isnan(decodeTemp(0xFFFF)));
  assert(fabs(decodeTemp(32768 + 245) - 24.5f) < 0.01f);
  Serial.println("self-check ok");
}

// Board batches wire the OLED to different I2C pins, so probe the known pairs
// and leave Wire on the one that answers. Same table as HelloWorld.ino.
static void beginDisplay() {
  static const struct { int sda, scl, rst; } kPins[] = {
    {21, 22, -1},  // generic ESP32 default I2C
    {5, 4, 16},    // "ESP32 OLED" clones
    {4, 15, 16},   // Heltec WiFi Kit 32
    {14, 13, -1},
  };
  uint8_t found = 0;
  for (const auto &p : kPins) {
    if (p.rst >= 0) {  // these boards tie the panel's reset to a GPIO
      pinMode(p.rst, OUTPUT);
      digitalWrite(p.rst, LOW);
      delay(20);
      digitalWrite(p.rst, HIGH);
      delay(50);
    }
    Wire.end();
    if (!Wire.begin(p.sda, p.scl, 400000)) continue;
    for (uint8_t addr : {0x3C, 0x3D}) {
      Wire.beginTransmission(addr);
      if (Wire.endTransmission() == 0) { found = addr; break; }
    }
    if (found) {
      Serial.printf("oled: 0x%02X on SDA=%d SCL=%d\n", found, p.sda, p.scl);
      break;
    }
  }
  if (!found) {  // keep running headless: BLE and Firebase do not need a panel
    Serial.println("oled: not found");
    Wire.end();
    Wire.begin(21, 22, 400000);
    found = 0x3C;
  }
  u8g2.setI2CAddress(found << 1);
  u8g2.setBusClock(400000);
  u8g2.begin();
}

void setup() {
  Serial.begin(115200);
  delay(300);
  selfCheck();

  beginDisplay();
  setStatus("booting");

  // Wi-Fi first: the captive portal needs the user, BLE does not.
  setStatus("wifi setup");
  WifiHelper::begin();
  FirebaseSync::begin();

  NimBLEDevice::init("togrill-display");
  NimBLEDevice::setPower(ESP_PWR_LVL_P9);
}

void loop() {
  static uint32_t lastTemp = 0, lastStatus = 0, lastSetpoint = 0, lastDraw = 0;
  static uint32_t lastAuxTemp = 0, lastAuxRetry = 0, lastScan = 0;
  static uint8_t setpointProbe = 0;
  uint32_t now = millis();

  if (!client || !client->isConnected()) txChar = nullptr;

  // A scan pass runs while either unit is missing -- not just at boot -- so a
  // controller switched on later, or one that walked out of range, rejoins on
  // its own. The pass is 3s and spaced 5s apart, which costs the connected unit
  // at most one skipped poll.
  // ponytail: the scan is synchronous, so the whole loop -- draw() included --
  // freezes for those 3s. Visible as a stutter while one unit stays away for a
  // long time; switch to NimBLE's callback scan (scan->start) if that bites.
  if ((!txChar || (!auxLinked() && !aux.known)) && (!lastScan || now - lastScan >= kRescanMs)) {
    lastScan = now;
    scanLinks();
    now = millis();
    lastScan = now;
    if (txChar) lastTemp = lastStatus = lastSetpoint = now;
  }

  if (txChar) {
    if (now - lastTemp >= kTempPollMs) {
      lastTemp = now;
      state.rssi = client->getRssi();
      requestTemps();
    }
    if (now - lastStatus >= kStatusPollMs) {
      lastStatus = now;
      requestStatus();
    }
    if (now - lastSetpoint >= kSetpointPollMs) {
      lastSetpoint = now;
      requestSetpoint(setpointProbe);
      setpointProbe = (setpointProbe + 1) % kMaxSetpoints;
    }
  }

  // The second unit runs on its own schedule: polled while linked, retried by
  // remembered address while not, so a reconnect needs no scan.
  now = millis();
  if (auxLinked()) {
    if (now - lastAuxTemp >= kTempPollMs) {
      lastAuxTemp = now;
      requestTemps(aux.tx);
    }
  } else if (aux.known && now - lastAuxRetry >= kAuxRetryMs) {
    lastAuxRetry = now;
    aux.tx = nullptr;
    connectAux();
  }

  // Cloud side: Wi-Fi upkeep, one Firebase request per pass at most, and the
  // remotely set target pushed to the controller when it changes.
  WifiHelper::loop();
  // Publish only a target the controller is actually holding: with the grill
  // link down there is none, and recording the default would draw a flat line
  // through every disconnect.
  FirebaseSync::loop(txChar ? writtenTarget : NAN);
  applyTarget();

  if (now - lastDraw >= 500) {
    lastDraw = now;
    draw();
  }
  delay(50);
}
