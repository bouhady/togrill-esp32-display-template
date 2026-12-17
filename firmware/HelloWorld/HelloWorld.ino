// Hello World on the onboard 0.96" SSD1306 OLED (ESP32 + CH340C board).
// Clone batches wire the OLED to different I2C pins, so scan the usual pairs
// instead of hardcoding one. ponytail: scan beats a config file nobody updates.
#include <Wire.h>
#include <U8g2lib.h>

struct Candidate { int sda, scl, rst; };
static const Candidate kCandidates[] = {
  {21, 22, -1},  // generic ESP32 default I2C
  {5, 4, 16},    // many "ESP32 OLED" clones
  {4, 15, 16},   // Heltec WiFi Kit 32
  {14, 13, -1},
};

U8G2_SSD1306_128X64_NONAME_F_HW_I2C u8g2(U8G2_R0, U8X8_PIN_NONE);

static bool oledAt(int sda, int scl, uint8_t addr) {
  Wire.end();
  if (!Wire.begin(sda, scl, 400000)) return false;
  Wire.beginTransmission(addr);
  return Wire.endTransmission() == 0;
}

void setup() {
  Serial.begin(115200);
  delay(300);
  Serial.println("\nscanning for SSD1306...");

  for (const Candidate &c : kCandidates) {
    if (c.rst >= 0) {  // hold reset high, these boards tie it to a GPIO
      pinMode(c.rst, OUTPUT);
      digitalWrite(c.rst, LOW);
      delay(20);
      digitalWrite(c.rst, HIGH);
      delay(50);
    }
    for (uint8_t addr : {0x3C, 0x3D}) {
      if (!oledAt(c.sda, c.scl, addr)) continue;
      Serial.printf("found 0x%02X on SDA=%d SCL=%d\n", addr, c.sda, c.scl);
      u8g2.setI2CAddress(addr << 1);
      u8g2.setBusClock(400000);
      u8g2.begin();
      u8g2.clearBuffer();
      u8g2.setFont(u8g2_font_ncenB10_tr);
      u8g2.drawStr(8, 28, "Hello World");
      u8g2.setFont(u8g2_font_5x7_tr);
      char line[32];
      snprintf(line, sizeof(line), "SDA %d  SCL %d  0x%02X", c.sda, c.scl, addr);
      u8g2.drawStr(8, 48, line);
      u8g2.sendBuffer();
      return;
    }
  }
  Serial.println("no SSD1306 found on any candidate pins");
}

void loop() {
  delay(5000);
}
