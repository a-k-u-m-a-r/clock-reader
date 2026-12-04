// E-paper driver for the CrowPanel 2.13" (SSD1680 or JD79661).
// The command sequences and LUTs come from Elecrow's example code:
// https://github.com/Elecrow-RD/CrowPanel-ESP32-2.13-E-paper-HMI-Display-with-122-250
#include "epd.h"
#include "config.h"

namespace epd {

static int chip = EPD_CHIP_SSD1680;
static uint8_t jdLutFlag = 0;

// ---- Low level (bit-banged SPI, as in Elecrow's code) -----------------------

static void wrByte(uint8_t d) {
  digitalWrite(PIN_EPD_CS, LOW);
  for (int i = 0; i < 8; i++) {
    digitalWrite(PIN_EPD_SCK, LOW);
    digitalWrite(PIN_EPD_MOSI, (d & 0x80) ? HIGH : LOW);
    digitalWrite(PIN_EPD_SCK, HIGH);
    d <<= 1;
  }
  digitalWrite(PIN_EPD_CS, HIGH);
}

static void cmd(uint8_t c) {
  digitalWrite(PIN_EPD_DC, LOW);
  wrByte(c);
  digitalWrite(PIN_EPD_DC, HIGH);
}

static void data(uint8_t d) {
  digitalWrite(PIN_EPD_DC, HIGH);
  wrByte(d);
}

// SSD1680: BUSY high while busy. JD79661: BUSY low while busy.
static void waitIdle(uint32_t timeoutMs = 10000) {
  const int busyLevel = (chip == EPD_CHIP_SSD1680) ? HIGH : LOW;
  uint32_t t0 = millis();
  while (digitalRead(PIN_EPD_BUSY) == busyLevel) {
    if (millis() - t0 > timeoutMs) {
      Serial.println("R2CLOCK WARN epd busy timeout");
      return;
    }
    delay(1);
  }
}

static void hwReset() {
  digitalWrite(PIN_EPD_RES, HIGH);
  delay(10);
  digitalWrite(PIN_EPD_RES, LOW);
  delay(20);
  digitalWrite(PIN_EPD_RES, HIGH);
  delay(100);
}

// ---- SSD1680 ---------------------------------------------------------------

static void ssdInit() {
  hwReset();
  waitIdle();
  cmd(0x12);  // software reset
  waitIdle();
  cmd(0x01); data(0xF9); data(0x00); data(0x00);  // 250 gate lines
  cmd(0x11); data(0x03);                          // X+, Y+
  cmd(0x44); data(0x00); data(0x0F);              // RAM X: 0..15 bytes
  cmd(0x45); data(0x00); data(0x00); data(0xF9); data(0x00);  // RAM Y: 0..249
  cmd(0x3C); data(0x01);                          // border
  cmd(0x18); data(0x80);                          // internal temperature sensor
  waitIdle();
}

static void ssdWriteRam(uint8_t reg, const uint8_t *buf) {
  cmd(0x4E); data(0x00);
  cmd(0x4F); data(0x00); data(0x00);
  cmd(reg);
  for (int i = 0; i < BUF_BYTES; i++) data(~buf[i]);  // RAM: 1 = white
}

static void ssdShow(const uint8_t *frame, const uint8_t *prev, bool full) {
  ssdInit();  // the panel sleeps between updates, so wake and set it up again
  ssdWriteRam(0x24, frame);                // new image
  ssdWriteRam(0x26, full ? frame : prev);  // "old" image used by partial mode
  if (full) {
    cmd(0x3C); data(0x01);
    cmd(0x22); data(0xF7);  // clock+DC-DC on, load LUT, mode 1 (full), power off
  } else {
    cmd(0x3C); data(0x80);
    cmd(0x22); data(0xFF);  // same, but mode 2 (partial)
  }
  cmd(0x20);
  waitIdle();
  cmd(0x10); data(0x01);  // deep sleep (RAM kept)
  delay(5);
}

// ---- JD79661 ---------------------------------------------------------------

static const uint8_t LUT_R20_GC[56] = {0x01, 0x00, 0x14, 0x14, 0x01, 0x00, 0x00, 0x01};
static const uint8_t LUT_R21_GC[56] = {0x01, 0x60, 0x14, 0x14, 0x01, 0x00, 0x00, 0x01};
static const uint8_t LUT_R22_GC[56] = {0x01, 0x20, 0x14, 0x14, 0x01, 0x00, 0x00, 0x01};
static const uint8_t LUT_R23_GC[56] = {0x01, 0x10, 0x14, 0x14, 0x01, 0x00, 0x00, 0x01};
static const uint8_t LUT_R24_GC[56] = {0x01, 0x90, 0x14, 0x14, 0x01, 0x00, 0x00, 0x01};

static const uint8_t LUT_R20_DU[56] = {0x01, 0x00, 0x14, 0x01, 0x01, 0x00, 0x00, 0x00};
static const uint8_t LUT_R21_DU[56] = {0x01, 0x00, 0x14, 0x01, 0x01, 0x00, 0x00, 0x00};
static const uint8_t LUT_R22_DU[56] = {0x01, 0x80, 0x14, 0x01, 0x01, 0x00, 0x00, 0x00};
static const uint8_t LUT_R23_DU[56] = {0x01, 0x40, 0x14, 0x01, 0x01, 0x00, 0x00, 0x00};
static const uint8_t LUT_R24_DU[56] = {0x01, 0x00, 0x14, 0x01, 0x01, 0x00, 0x00, 0x00};

static void jdLutReg(uint8_t reg, const uint8_t *lut) {
  cmd(reg);
  for (int i = 0; i < 56; i++) data(lut[i]);
}

// Loads the LUTs the way Elecrow's code does, including swapping the
// 0x22/0x23 tables on every other call.
static void jdLoadLut(const uint8_t *r20, const uint8_t *r21, const uint8_t *r22,
                      const uint8_t *r23, const uint8_t *r24) {
  jdLutReg(0x20, r20);
  jdLutReg(0x21, r21);
  jdLutReg(0x24, r24);
  if (jdLutFlag == 0) {
    jdLutReg(0x22, r22);
    jdLutReg(0x23, r23);
    jdLutFlag = 1;
  } else {
    jdLutReg(0x23, r22);
    jdLutReg(0x22, r23);
    jdLutFlag = 0;
  }
}

static void jdInit() {
  hwReset();
  cmd(0x00); data(0xF7); data(0x8A);
  cmd(0x01); data(0x03); data(0x00); data(0x3F); data(0x3F); data(0x03);
  cmd(0x03); data(0x00);
  cmd(0x06); data(0x27); data(0x27); data(0x2F);
  cmd(0x30); data(0x0D);
  cmd(0x60); data(0x22);
  cmd(0x82); data(0x07);
  cmd(0xE3); data(0x88);
  cmd(0x41); data(0x00);
  cmd(0x61); data(0x80); data(0x00); data(0xFA);  // 128 x 250
  cmd(0x65); data(0x00); data(0x00); data(0x00);
  cmd(0x50); data(0xB7);
}

static void jdClear() {
  cmd(0x10);
  for (int i = 0; i < BUF_BYTES; i++) data(0xFF);
  cmd(0x13);
  for (int i = 0; i < BUF_BYTES; i++) data(0xFF);
  jdLoadLut(LUT_R20_GC, LUT_R21_GC, LUT_R22_GC, LUT_R23_GC, LUT_R24_GC);
  cmd(0x17); data(0xA5);
  waitIdle();
}

static void jdShow(const uint8_t *frame, const uint8_t *prev, bool full) {
  cmd(0x50); data(0xD7);  // data polarity used by Elecrow's image path (1 = black)
  if (full || !JD79661_EXPERIMENTAL_PARTIAL) {
    cmd(0x13);
    for (int i = 0; i < BUF_BYTES; i++) data(frame[i]);
    jdLoadLut(LUT_R20_GC, LUT_R21_GC, LUT_R22_GC, LUT_R23_GC, LUT_R24_GC);
  } else {
    cmd(0x10);
    for (int i = 0; i < BUF_BYTES; i++) data(prev[i]);
    cmd(0x13);
    for (int i = 0; i < BUF_BYTES; i++) data(frame[i]);
    jdLoadLut(LUT_R20_DU, LUT_R21_DU, LUT_R22_DU, LUT_R23_DU, LUT_R24_DU);
  }
  cmd(0x17); data(0xA5);  // refresh
  waitIdle();
}

// ---- Public -----------------------------------------------------------------

// After a hardware reset, an idle SSD1680 drives BUSY low and an idle
// JD79661 drives it high.
static int detectChip() {
  hwReset();
  delay(50);
  int highs = 0;
  for (int i = 0; i < 10; i++) {
    if (digitalRead(PIN_EPD_BUSY) == HIGH) highs++;
    delay(10);
  }
  return (highs >= 8) ? EPD_CHIP_JD79661 : EPD_CHIP_SSD1680;
}

int begin(int forcedChip) {
  pinMode(PIN_EPD_POWER, OUTPUT);
  digitalWrite(PIN_EPD_POWER, HIGH);
  pinMode(PIN_EPD_SCK, OUTPUT);
  pinMode(PIN_EPD_MOSI, OUTPUT);
  pinMode(PIN_EPD_RES, OUTPUT);
  pinMode(PIN_EPD_DC, OUTPUT);
  pinMode(PIN_EPD_CS, OUTPUT);
  pinMode(PIN_EPD_BUSY, INPUT);
  digitalWrite(PIN_EPD_CS, HIGH);
  delay(50);

  chip = (forcedChip == EPD_CHIP_AUTO) ? detectChip() : forcedChip;

  if (chip == EPD_CHIP_JD79661) {
    jdInit();
    jdClear();
  }
  // SSD1680 is initialised on every show(); the first show is a full refresh.
  return chip;
}

void show(const uint8_t *frame, const uint8_t *prev, bool full) {
  if (chip == EPD_CHIP_JD79661) jdShow(frame, prev, full);
  else ssdShow(frame, prev, full);
}

bool partialSupported() {
  return chip == EPD_CHIP_SSD1680 || JD79661_EXPERIMENTAL_PARTIAL;
}

const char *chipName() {
  return chip == EPD_CHIP_JD79661 ? "JD79661" : "SSD1680";
}

}  // namespace epd
