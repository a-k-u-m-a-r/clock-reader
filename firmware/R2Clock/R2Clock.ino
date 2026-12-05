// R2 Clock: an e-paper clock for the Elecrow CrowPanel ESP32-S3 2.13".
//
// Gets the time from the computer over USB serial (see host/r2clock_sync.py),
// keeps time on its own crystal between syncs, and asks the computer for the
// time again every few minutes. No WiFi or Bluetooth.
//
// Serial protocol (115200 baud, newline-terminated lines):
//   device -> host  R2CLOCK HELLO <version> chip=<name>
//                   R2CLOCK SYNC <millis>          request for the time
//                   R2CLOCK OK adj_ms=<n> since_s=<n>
//   host -> device  T <epoch_ms> <utc_offset_s> <echo_millis> <12|24> <interval_s>
//                   S <cpu%> <gpu%|-1> <ram%> <ram_used_gb> <ram_total_gb> <down_Bps> <up_Bps>
//                     [<cpu_temp_c|-1> <gpu_temp_c|-1>]
//                   P <rank 0-2> <cpu%|-1> <mem_mb> <name...>   top processes
//                   V <level 0-100> <muted 0|1>   volume changed: shown for a few seconds
//                   N <computer name>             shown on the clock screen (sent every 5 s)
//                   O <mac|windows|linux>         computer's OS: Apple/Windows logo next to the time
//                   PING   (the device replies R2CLOCK PONG)
//                   FULL   (forces a full refresh)
//   device -> host  R2CLOCK KEY <name>             button press; the host turns
//                                                  UP/DOWN/OK (the dial) into volume up/down/mute

#include <Adafruit_GFX.h>
#include <Fonts/FreeSans9pt7b.h>
#include <Fonts/FreeSansBold12pt7b.h>
#include <Fonts/FreeSansBold9pt7b.h>
#include <sys/time.h>
#include <time.h>

#include "config.h"
#include "epd.h"

#define FW_VERSION "1.0"

static const int W = 250, H = 122;
static const uint16_t INK = 1;

static GFXcanvas1 canvas(W, H);
static uint8_t frame[epd::BUF_BYTES];
static uint8_t prevFrame[epd::BUF_BYTES];

// ---- Clock state ------------------------------------------------------------
static bool synced = false;
static int32_t tzOffsetS = 0;
static bool use24h = true;
static uint32_t syncIntervalS = DEFAULT_SYNC_INTERVAL_S;
static uint32_t lastSyncMs = 0;
static int64_t lastSyncEpochMs = 0;

static char hostName[32] = "";  // computer we sync with (from the "N" line)
// The host sends "N <name>" every 5 s; no "N" for HOST_TIMEOUT_MS = disconnected
// (e.g. a KVM switch moved the clock to a computer that isn't running the script).
static const uint32_t HOST_TIMEOUT_MS = 12000;
static uint32_t hostSeenMs = 0;
static bool hostConnected = false;

// The computer's OS (from the "O" line), shown as a logo beside the time.
enum HostOs { OS_UNKNOWN, OS_MAC, OS_WINDOWS, OS_LINUX };
static int hostOs = OS_UNKNOWN;

static uint32_t lastRequestMs = 0;
static bool requestPending = false;

// ---- Screens and buttons ------------------------------------------------------
enum Screen { SCREEN_TIME, SCREEN_STATS, SCREEN_PROCS, SCREEN_COUNT };
static int screen = SCREEN_TIME;
static uint32_t lastStatsDrawMs = 0;

struct Stats {
  float cpu, gpu, ramPct, ramUsedGb, ramTotalGb, downBps, upBps, cpuTemp, gpuTemp;
  uint32_t rxMs;
  bool have;
};
static Stats stats = {};

struct Proc {
  float cpu;  // < 0: empty slot
  float memMb;
  char name[32];
};
static Proc procs[3];

// Pop-ups (volume level, "Connected to <computer>"): drawn once things have
// been still for popupSettleMs, kept on screen for POPUP_SHOW_MS after drawing,
// then the previous screen returns.
enum PopupKind { POPUP_VOLUME, POPUP_HOST };
static const uint32_t VOLUME_SETTLE_MS = 300, POPUP_SHOW_MS = 3000;
static int popupKind = POPUP_VOLUME;
static uint32_t popupRxMs = 0, popupShownMs = 0, popupSettleMs = 0;
static bool popupDirty = false, popupShowing = false;
static int volLevel = 0;
static bool volMuted = false;

static void showPopup(int kind, uint32_t settleMs) {
  popupKind = kind;
  popupSettleMs = settleMs;
  popupRxMs = millis();
  popupDirty = true;
}
static uint32_t procsRxMs = 0;
static bool haveProcs = false;

enum Key { KEY_MENU, KEY_EXIT, KEY_UP, KEY_DOWN, KEY_OK, KEY_COUNT };
static const uint8_t KEY_PINS[KEY_COUNT] = {PIN_KEY_MENU, PIN_KEY_EXIT, PIN_KEY_UP, PIN_KEY_DOWN, PIN_KEY_OK};
static const char *KEY_NAMES[KEY_COUNT] = {"MENU", "EXIT", "UP", "DOWN", "OK"};
static volatile uint32_t keyPressed = 0;  // bitmask set from interrupts
static volatile uint32_t keyLastMs[KEY_COUNT];
static uint32_t keyHoldStart[KEY_COUNT], keyLastRepeat[KEY_COUNT];  // dial auto-repeat

// Interrupts catch presses even while the panel is busy refreshing.
static void IRAM_ATTR onKey(void *arg) {
  int k = (int)(intptr_t)arg;
  uint32_t now = millis();
  if (now - keyLastMs[k] > 250) {
    keyLastMs[k] = now;
    keyPressed |= 1u << k;
  }
}

static int64_t lastDrawnMinute = -1;
static bool forceRedraw = true;
static bool forceFull = true;
static int partialCount = 0;

static int64_t nowEpochMs() {
  struct timeval tv;
  gettimeofday(&tv, nullptr);
  return (int64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

// ---- Drawing ----------------------------------------------------------------

// Seven-segment digits drawn as hexagonal bars.
static void hseg(int x1, int x2, int cy, int h) {
  canvas.fillRect(x1 + h, cy - h, x2 - x1 - 2 * h + 1, 2 * h + 1, INK);
  canvas.fillTriangle(x1, cy, x1 + h, cy - h, x1 + h, cy + h, INK);
  canvas.fillTriangle(x2, cy, x2 - h, cy - h, x2 - h, cy + h, INK);
}

static void vseg(int cx, int y1, int y2, int h) {
  canvas.fillRect(cx - h, y1 + h, 2 * h + 1, y2 - y1 - 2 * h + 1, INK);
  canvas.fillTriangle(cx, y1, cx - h, y1 + h, cx + h, y1 + h, INK);
  canvas.fillTriangle(cx, y2, cx - h, y2 - h, cx + h, y2 - h, INK);
}

// Segment bits: a=0 b=1 c=2 d=3 e=4 f=5 g=6
static const uint8_t DIGIT_SEGS[10] = {0x3F, 0x06, 0x5B, 0x4F, 0x66, 0x6D, 0x7D, 0x07, 0x7F, 0x6F};
static const uint8_t SEG_DASH = 0x40;
static const uint8_t SEG_BLANK = 0x00;

static void drawDigit(int x, int y, int w, int h, uint8_t segs) {
  const int t = 4;  // bar half-thickness, so bars are 9 px thick
  const int g = 2;  // gap between bars
  int L = x + t, R = x + w - 1 - t;
  int T = y + t, M = y + h / 2, B = y + h - 1 - t;
  if (segs & 0x01) hseg(L + g, R - g, T, t);  // a
  if (segs & 0x40) hseg(L + g, R - g, M, t);  // g
  if (segs & 0x08) hseg(L + g, R - g, B, t);  // d
  if (segs & 0x20) vseg(L, T + g, M - g, t);  // f
  if (segs & 0x02) vseg(R, T + g, M - g, t);  // b
  if (segs & 0x10) vseg(L, M + g, B - g, t);  // e
  if (segs & 0x04) vseg(R, M + g, B - g, t);  // c
}

// Apple logo, w pixels wide and about 1.15 w tall, top-left at (x, y).
// Drawn from circles and ellipses: two ellipses for the body, a notch at the
// top and bottom, a bite on the right, and a leaf made from two overlapping circles.
static void drawAppleLogo(int x, int y, int w) {
  auto circ = [](float u, float v, float cx, float cy, float r) {
    return (u - cx) * (u - cx) + (v - cy) * (v - cy) <= r * r;
  };
  auto ell = [](float u, float v, float cx, float cy, float rx, float ry) {
    float a = (u - cx) / rx, b = (v - cy) / ry;
    return a * a + b * b <= 1;
  };
  int h = w * 6 / 5;
  for (int py = 0; py < h; py++) {
    float v = (py + 0.5f) / w;  // 0 at the top, in units of the width
    for (int px = 0; px < w; px++) {
      float u = (px + 0.5f) / w - 0.5f;  // -0.5 .. 0.5, 0 = centre
      bool body = (ell(u, v, -0.19f, 0.72f, 0.31f, 0.42f) || ell(u, v, 0.19f, 0.72f, 0.31f, 0.42f)) &&
                  !circ(u, v, 0, 0.26f, 0.10f) && !circ(u, v, 0, 1.22f, 0.10f) &&
                  !circ(u, v, 0.50f, 0.56f, 0.17f);  // bite
      bool leaf = circ(u, v, 0.218f, 0.244f, 0.225f) && circ(u, v, -0.018f, 0.076f, 0.225f);
      if (body || leaf) canvas.drawPixel(x + px, y + py, INK);
    }
  }
}

// Windows logo: four squares in a 2x2 grid, s pixels square, top-left at (x, y).
static void drawWindowsLogo(int x, int y, int s) {
  const int g = 2, q = (s - g) / 2;
  canvas.fillRect(x, y, q, q, INK);
  canvas.fillRect(x + q + g, y, q, q, INK);
  canvas.fillRect(x, y + q + g, q, q, INK);
  canvas.fillRect(x + q + g, y + q + g, q, q, INK);
}

// OS logo centred on (cx, cy). Returns false if there is none to draw.
static bool drawOsLogo(int os, int cx, int cy) {
  if (os == OS_MAC) {
    const int w = 30;
    drawAppleLogo(cx - w / 2, cy - w * 6 / 10, w);
  } else if (os == OS_WINDOWS) {
    const int s = 26;
    drawWindowsLogo(cx - s / 2, cy - s / 2, s);
  } else {
    return false;
  }
  return true;
}

// ampm == nullptr and no logo: 24-hour layout, centred. Otherwise the digits
// are a bit narrower and shifted left to make room on the right for the OS
// logo (top) and "AM"/"PM" (bottom).
static void drawBigTime(const uint8_t segs[4], const char *ampm = nullptr, int logo = OS_UNKNOWN) {
  const int dh = 78, y = 6;
  const bool hasLogo = logo == OS_MAC || logo == OS_WINDOWS;
  const bool narrow = ampm || hasLogo;
  const int dw = narrow ? 40 : 44, gap = narrow ? 6 : 8, colonGap = narrow ? 9 : 10;
  const int x1 = narrow ? 4 : 19;
  const int x2 = x1 + dw + gap, colonX = x2 + dw + colonGap, x3 = colonX + colonGap, x4 = x3 + dw + gap;
  drawDigit(x1, y, dw, dh, segs[0]);
  drawDigit(x2, y, dw, dh, segs[1]);
  canvas.fillRect(colonX - 4, y + dh * 3 / 10 - 4, 9, 9, INK);
  canvas.fillRect(colonX - 4, y + dh * 7 / 10 - 4, 9, 9, INK);
  drawDigit(x3, y, dw, dh, segs[2]);
  drawDigit(x4, y, dw, dh, segs[3]);
  // Right-hand column: the logo sits above AM/PM (whose top is about y + 60),
  // or in the middle of the digits' height in the 24-hour layout.
  const int colCx = (x4 + dw + W - 2) / 2;
  if (hasLogo) drawOsLogo(logo, colCx, ampm ? y + 28 : y + dh / 2);
  if (ampm) {
    canvas.setFont(&FreeSansBold12pt7b);
    canvas.setTextColor(INK);
    int16_t bx, by;
    uint16_t bw, bh;
    canvas.getTextBounds(ampm, 0, 0, &bx, &by, &bw, &bh);
    int left = x4 + dw, right = W - 2;
    canvas.setCursor(left + (right - left - (int)bw) / 2 - bx, y + dh - 1);  // bottom-aligned with digits
    canvas.print(ampm);
  }
}

// Shorten buf (ending it with "..") until it is at most maxW pixels wide in the current font.
static void fitText(char *buf, int maxW) {
  int16_t bx, by;
  uint16_t bw, bh;
  size_t len = strlen(buf);
  canvas.getTextBounds(buf, 0, 0, &bx, &by, &bw, &bh);
  while (len > 2 && bx + (int)bw > maxW) {
    buf[--len] = 0;
    buf[len - 1] = '.';
    buf[len - 2] = '.';
    canvas.getTextBounds(buf, 0, 0, &bx, &by, &bw, &bh);
  }
}

static int textWidth(const char *s) {
  int16_t bx, by;
  uint16_t bw, bh;
  canvas.getTextBounds(s, 0, 0, &bx, &by, &bw, &bh);
  return bx + bw;
}

static void drawFooter(const char *left, const char *right) {
  canvas.drawFastHLine(6, 93, W - 12, INK);
  canvas.setTextColor(INK);
  canvas.setFont(&FreeSansBold9pt7b);
  canvas.setCursor(8, 114);
  canvas.print(left);
  int leftEnd = 8 + textWidth(left);
  canvas.setFont(&FreeSans9pt7b);
  char buf[40];
  strncpy(buf, right, sizeof buf - 1);
  buf[sizeof buf - 1] = 0;
  fitText(buf, W - 8 - (leftEnd + 10));
  int16_t bx, by;
  uint16_t bw, bh;
  canvas.getTextBounds(buf, 0, 0, &bx, &by, &bw, &bh);
  canvas.setCursor(W - 8 - bw - bx, 114);
  canvas.print(buf);
}

static void formatAgo(char *out, size_t n, uint32_t s) {
  if (s < 3600) snprintf(out, n, "%lum", (unsigned long)(s / 60));
  else if (s < 86400) snprintf(out, n, "%luh", (unsigned long)(s / 3600));
  else snprintf(out, n, "%lud", (unsigned long)(s / 86400));
}

static void renderClock(const struct tm &t) {
  canvas.fillScreen(0);
  int hour = t.tm_hour;
  bool pm = hour >= 12;
  if (!use24h) {
    hour %= 12;
    if (hour == 0) hour = 12;
  }
  uint8_t segs[4] = {
      DIGIT_SEGS[hour / 10], DIGIT_SEGS[hour % 10],
      DIGIT_SEGS[t.tm_min / 10], DIGIT_SEGS[t.tm_min % 10]};
  if (!use24h && hour < 10) segs[0] = SEG_BLANK;
  drawBigTime(segs, use24h ? nullptr : (pm ? "PM" : "AM"), hostConnected ? hostOs : OS_UNKNOWN);

  static const char *DAYS[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
  static const char *MONTHS[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                 "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
  char date[32];
  snprintf(date, sizeof date, "%s %02d %s %d", DAYS[t.tm_wday], t.tm_mday,
           MONTHS[t.tm_mon], t.tm_year + 1900);

  char status[32];  // the computer's name, or a warning if the clock has lost it
  snprintf(status, sizeof status, "%s", hostConnected ? hostName : "disconnected");
  uint32_t ago = (millis() - lastSyncMs) / 1000;
  if (ago > syncIntervalS * 2 + 60) {
    char a[12];
    formatAgo(a, sizeof a, ago);
    snprintf(status, sizeof status, "no sync %s", a);
  }
  drawFooter(date, status);
}

static void renderWaiting() {
  canvas.fillScreen(0);
  uint8_t segs[4] = {SEG_DASH, SEG_DASH, SEG_DASH, SEG_DASH};
  drawBigTime(segs);
  drawFooter("Waiting for USB", "time sync");
}

// ---- Stats screen -------------------------------------------------------------

static void printRight(const char *s, int rightX, int baseline) {
  int16_t bx, by;
  uint16_t bw, bh;
  canvas.getTextBounds(s, 0, 0, &bx, &by, &bw, &bh);
  canvas.setCursor(rightX - bw - bx, baseline);
  canvas.print(s);
}

static void formatRate(char *out, size_t n, float bps) {
  if (bps < 1000) snprintf(out, n, "%.0f B/s", bps);
  else if (bps < 10e3) snprintf(out, n, "%.1f KB/s", bps / 1e3);
  else if (bps < 1e6) snprintf(out, n, "%.0f KB/s", bps / 1e3);
  else if (bps < 100e6) snprintf(out, n, "%.1f MB/s", bps / 1e6);
  else snprintf(out, n, "%.0f MB/s", bps / 1e6);
}

// Shared header for info screens: title on the left, current time on the right.
static const int VALUE_RIGHT = 246;
static void drawHeader(const char *title) {
  canvas.fillScreen(0);
  canvas.setTextColor(INK);
  canvas.setFont(&FreeSansBold9pt7b);
  char hhmm[12] = "--:--";
  if (synced) {
    time_t lt = (time_t)(nowEpochMs() / 1000 + tzOffsetS);
    struct tm t;
    gmtime_r(&lt, &t);
    int h = t.tm_hour;
    if (!use24h) { h %= 12; if (h == 0) h = 12; }
    snprintf(hhmm, sizeof hhmm, "%d:%02d%s", h, t.tm_min, use24h ? "" : (t.tm_hour >= 12 ? " PM" : " AM"));
  }
  printRight(hhmm, VALUE_RIGHT, 14);
  char buf[40];
  strncpy(buf, title, sizeof buf - 1);
  buf[sizeof buf - 1] = 0;
  fitText(buf, VALUE_RIGHT - textWidth(hhmm) - 4 - 12);
  canvas.setCursor(4, 14);
  canvas.print(buf);
  canvas.drawFastHLine(4, 20, W - 8, INK);
}

static bool drawNoData(bool have, uint32_t rxMs) {
  if (have && (millis() - rxMs) < STATS_STALE_S * 1000UL) return false;
  canvas.setFont(&FreeSans9pt7b);
  canvas.setCursor(10, 60);
  canvas.print(have ? "No data from computer" : "Waiting for data...");
  canvas.setCursor(10, 84);
  canvas.print("Run r2clock_sync.py");
  return true;
}

// Temperature right-aligned at rightX, with a drawn degree sign (the fonts are ASCII only).
static void drawTemp(float c, int rightX, int baseline) {
  if (c < 0) {
    printRight("--", rightX, baseline);
    return;
  }
  char s[8];
  snprintf(s, sizeof s, "%.0f", c);
  printRight(s, rightX - 7, baseline);
  canvas.drawCircle(rightX - 3, baseline - 11, 2, INK);
}

// One row: LABEL [bar] pct  extra. pct < 0 means not available.
static const int BAR_X = 48, BAR_W = 96, PCT_RIGHT = 196;
static void statRow(int y, const char *label, float pct) {
  canvas.setFont(&FreeSansBold9pt7b);
  canvas.setCursor(4, y + 15);
  canvas.print(label);
  canvas.drawRect(BAR_X, y + 3, BAR_W, 14, INK);
  canvas.setFont(&FreeSans9pt7b);
  if (pct >= 0) {
    int fill = (int)(constrain(pct, 0.0f, 100.0f) / 100.0f * (BAR_W - 4) + 0.5f);
    canvas.fillRect(BAR_X + 2, y + 5, fill, 10, INK);
    char v[8];
    snprintf(v, sizeof v, "%.0f%%", pct);
    printRight(v, PCT_RIGHT, y + 15);
  } else {
    canvas.drawLine(BAR_X, y + 16, BAR_X + BAR_W - 1, y + 3, INK);
    printRight("n/a", PCT_RIGHT, y + 15);
  }
}

static void renderStats() {
  drawHeader("SYSTEM");
  if (drawNoData(stats.have, stats.rxMs)) return;

  statRow(24, "CPU", stats.cpu);
  drawTemp(stats.cpuTemp, VALUE_RIGHT, 24 + 15);
  statRow(48, "GPU", stats.gpu);
  drawTemp(stats.gpuTemp, VALUE_RIGHT, 48 + 15);
  statRow(72, "RAM", stats.ramPct);
  char v[12];
  snprintf(v, sizeof v, "%.0fG", stats.ramUsedGb);
  printRight(v, VALUE_RIGHT, 72 + 15);

  // Network: down and up rates with small arrows.
  const int y = 96;
  canvas.setFont(&FreeSansBold9pt7b);
  canvas.setCursor(4, y + 15);
  canvas.print("NET");
  canvas.setFont(&FreeSans9pt7b);
  char down[16], up[16];
  formatRate(down, sizeof down, stats.downBps);
  formatRate(up, sizeof up, stats.upBps);
  int x = BAR_X;
  canvas.fillTriangle(x, y + 5, x + 9, y + 5, x + 4, y + 14, INK);  // down arrow
  canvas.setCursor(x + 13, y + 15);
  canvas.print(down);
  x = 152;
  canvas.fillTriangle(x, y + 14, x + 9, y + 14, x + 4, y + 5, INK);  // up arrow
  canvas.setCursor(x + 13, y + 15);
  canvas.print(up);
}

// Print `s` at (x, baseline), cut short with ".." so it ends before maxRight.
static void printClipped(const char *s, int x, int baseline, int maxRight) {
  char buf[40];
  strncpy(buf, s, sizeof buf - 1);
  buf[sizeof buf - 1] = 0;
  int16_t bx, by;
  uint16_t bw, bh;
  size_t len = strlen(buf);
  canvas.getTextBounds(buf, 0, 0, &bx, &by, &bw, &bh);
  while (len > 1 && x + bx + (int)bw > maxRight) {
    buf[--len] = 0;
    buf[len - 1] = '.';
    if (len >= 2) buf[len - 2] = '.';
    canvas.getTextBounds(buf, 0, 0, &bx, &by, &bw, &bh);
  }
  canvas.setCursor(x, baseline);
  canvas.print(buf);
}

static void renderProcs() {
  drawHeader("TOP PROCESSES");
  if (drawNoData(haveProcs, procsRxMs)) return;

  for (int i = 0; i < 3; i++) {
    const Proc &p = procs[i];
    int y = 24 + i * 33;
    if (p.cpu < 0) continue;
    canvas.setFont(&FreeSansBold9pt7b);
    char rank[4];
    snprintf(rank, sizeof rank, "%d", i + 1);
    canvas.setCursor(4, y + 14);
    canvas.print(rank);
    printClipped(p.name, 20, y + 14, 186);
    char v[12];
    snprintf(v, sizeof v, "%.0f%%", p.cpu);
    printRight(v, VALUE_RIGHT, y + 14);

    // Second line: memory, plus a thin CPU bar (100% = one full core).
    canvas.setFont(nullptr);  // built-in 6x8 font
    char mem[16];
    if (p.memMb >= 1000) snprintf(mem, sizeof mem, "%.1f GB", p.memMb / 1000);
    else snprintf(mem, sizeof mem, "%.0f MB", p.memMb);
    canvas.setCursor(20, y + 19);
    canvas.print(mem);
    int barX = 80, barW = VALUE_RIGHT - barX;
    canvas.drawRect(barX, y + 20, barW, 6, INK);
    int fill = (int)(constrain(p.cpu, 0.0f, 100.0f) / 100.0f * (barW - 2));
    canvas.fillRect(barX + 1, y + 21, fill, 4, INK);
  }
}

static void renderVolume() {
  drawHeader("VOLUME");
  if (volMuted) {
    canvas.setFont(&FreeSansBold12pt7b);
    int16_t bx, by;
    uint16_t bw, bh;
    canvas.getTextBounds("MUTED", 0, 0, &bx, &by, &bw, &bh);
    canvas.setCursor((W - bw) / 2 - bx, 68);
    canvas.print("MUTED");
  } else {
    // Big seven-segment number, centred, with a "%" after it.
    const int dw = 30, dh = 52, gap = 6, y = 26;
    int n = volLevel >= 100 ? 3 : (volLevel >= 10 ? 2 : 1);
    int total = n * dw + (n - 1) * gap + 24;
    int x = (W - total) / 2;
    int digits[3] = {volLevel / 100, (volLevel / 10) % 10, volLevel % 10};
    for (int i = 3 - n; i < 3; i++) {
      drawDigit(x, y, dw, dh, DIGIT_SEGS[digits[i]]);
      x += dw + gap;
    }
    canvas.setFont(&FreeSansBold12pt7b);
    canvas.setCursor(x, y + dh - 1);
    canvas.print("%");
  }
  // Bar across the bottom.
  const int bx = 10, by = 92, bw = W - 20, bh = 20;
  canvas.drawRect(bx, by, bw, bh, INK);
  if (!volMuted) {
    int fill = (int)(constrain(volLevel, 0, 100) / 100.0f * (bw - 4) + 0.5f);
    canvas.fillRect(bx + 2, by + 2, fill, bh - 4, INK);
  }
}

static void renderHostPopup() {
  drawHeader("USB");
  canvas.setFont(&FreeSans9pt7b);
  const char *label = "Connected to";
  canvas.setCursor((W - textWidth(label)) / 2, 52);
  canvas.print(label);
  canvas.setFont(&FreeSansBold12pt7b);
  char buf[40];
  strncpy(buf, hostName[0] ? hostName : "computer", sizeof buf - 1);
  buf[sizeof buf - 1] = 0;
  fitText(buf, W - 12);
  canvas.setCursor((W - textWidth(buf)) / 2, 88);
  canvas.print(buf);
}

// Copy the canvas (250x122, landscape) into the panel's RAM layout.
static void canvasToFrame() {
  memset(frame, 0, sizeof frame);
  for (int y = 0; y < H; y++) {
    for (int x = 0; x < W; x++) {
      if (!canvas.getPixel(x, y)) continue;
      int px = x, py = y;
#if FLIP_180
      px = W - 1 - px;
      py = H - 1 - py;
#endif
#if MIRROR_X
      px = W - 1 - px;
#endif
#if MIRROR_Y
      py = H - 1 - py;
#endif
      int col = py;
      int row = W - 1 - px;
      frame[row * epd::ROW_BYTES + col / 8] |= 0x80 >> (col % 8);
    }
  }
#if INVERT_COLORS
  for (int i = 0; i < epd::BUF_BYTES; i++) frame[i] ^= 0xFF;
#endif
}

static void pushFrame() {
  canvasToFrame();
  bool full = forceFull || !epd::partialSupported() || partialCount >= FULL_REFRESH_EVERY;
  epd::show(frame, prevFrame, full);
  partialCount = full ? 0 : partialCount + 1;
  forceFull = false;
  memcpy(prevFrame, frame, sizeof frame);
}

// ---- Serial protocol --------------------------------------------------------

static void sendSyncRequest() {
  Serial.printf("R2CLOCK SYNC %lu\n", (unsigned long)millis());
  lastRequestMs = millis();
  requestPending = true;
}

static void applyTime(int64_t epochMs, int32_t tz, uint32_t echoMs, int fmt, uint32_t interval) {
  uint32_t now = millis();
  if (echoMs != 0) {
    uint32_t rtt = now - echoMs;
    if (rtt < 5000) epochMs += rtt / 2;  // half the round trip
  }
  int64_t before = nowEpochMs();
  struct timeval tv;
  tv.tv_sec = (time_t)(epochMs / 1000);
  tv.tv_usec = (suseconds_t)((epochMs % 1000) * 1000);
  settimeofday(&tv, nullptr);

  long adj = synced ? (long)(epochMs - before) : 0;
  long since = synced ? (long)((before - lastSyncEpochMs) / 1000) : 0;

  bool firstSync = !synced;
  bool fmtChanged = ((fmt == 12 || fmt == 24) && (fmt == 24) != use24h) || tz != tzOffsetS;
  synced = true;
  tzOffsetS = tz;
  if (fmt == 12 || fmt == 24) use24h = (fmt == 24);
  if (interval >= 10 && interval <= 86400) syncIntervalS = interval;
  lastSyncMs = now;
  lastSyncEpochMs = epochMs;
  requestPending = false;

  if (firstSync || fmtChanged || labs(adj) > 30000) forceRedraw = true;
  Serial.printf("R2CLOCK OK adj_ms=%ld since_s=%ld\n", adj, since);
}

static void handleLine(char *line) {
  if (line[0] == 'T' && line[1] == ' ') {
    char *p = line + 2, *end;
    int64_t epochMs = strtoll(p, &end, 10);
    if (end == p || epochMs < 1600000000000LL) {
      Serial.println("R2CLOCK ERR bad time");
      return;
    }
    p = end;
    int32_t tz = strtol(p, &end, 10); p = end;
    uint32_t echo = strtoul(p, &end, 10); p = end;
    int fmt = strtol(p, &end, 10); p = end;
    uint32_t interval = strtoul(p, &end, 10);
    applyTime(epochMs, tz, echo, fmt, interval);
  } else if (line[0] == 'S' && line[1] == ' ') {
    char *p = line + 2, *end;
    float v[9] = {0, 0, 0, 0, 0, 0, 0, -1, -1};
    for (int i = 0; i < 9; i++) {
      float f = strtof(p, &end);
      if (end == p) {
        if (i < 7) return;  // malformed: ignore
        break;              // temperatures are optional
      }
      v[i] = f;
      p = end;
    }
    stats = {v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8], millis(), true};
  } else if (line[0] == 'P' && line[1] == ' ') {
    char *p = line + 2, *end;
    long rank = strtol(p, &end, 10);
    if (end == p || rank < 0 || rank > 2) return;
    p = end;
    float cpu = strtof(p, &end); p = end;
    float mem = strtof(p, &end); p = end;
    while (*p == ' ') p++;
    Proc &pr = procs[rank];
    pr.cpu = cpu;
    pr.memMb = mem;
    strncpy(pr.name, p, sizeof pr.name - 1);
    pr.name[sizeof pr.name - 1] = 0;
    procsRxMs = millis();
    haveProcs = true;
  } else if (line[0] == 'N' && line[1] == ' ') {
    bool changed = strncmp(hostName, line + 2, sizeof hostName - 1) != 0;
    if (changed) {
      strncpy(hostName, line + 2, sizeof hostName - 1);
      hostName[sizeof hostName - 1] = 0;
    }
    hostSeenMs = millis();
    if (changed || !hostConnected) {
      hostConnected = true;
      showPopup(POPUP_HOST, 0);  // the previous screen is redrawn afterwards
    }
  } else if (line[0] == 'O' && line[1] == ' ') {
    const char *os = line + 2;
    int o = strcmp(os, "mac") == 0       ? OS_MAC
            : strcmp(os, "windows") == 0 ? OS_WINDOWS
            : strcmp(os, "linux") == 0   ? OS_LINUX
                                         : OS_UNKNOWN;
    if (o != hostOs) {
      hostOs = o;
      forceRedraw = true;
    }
  } else if (line[0] == 'V' && line[1] == ' ') {
    char *p = line + 2, *end;
    long level = strtol(p, &end, 10);
    if (end == p) return;
    p = end;
    volLevel = constrain((int)level, 0, 100);
    volMuted = strtol(p, &end, 10) != 0;
    showPopup(POPUP_VOLUME, VOLUME_SETTLE_MS);
  } else if (strcmp(line, "PING") == 0) {
    Serial.println("R2CLOCK PONG");
  } else if (strcmp(line, "FULL") == 0) {
    forceFull = true;
    forceRedraw = true;
  }
}

static void pollSerial() {
  static char buf[128];
  static size_t len = 0;
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\r') continue;
    if (c == '\n') {
      buf[len] = 0;
      if (len) handleLine(buf);
      len = 0;
    } else if (len < sizeof buf - 1) {
      buf[len++] = c;
    } else {
      len = 0;  // line too long: drop it
    }
  }
}

// ---- Main -------------------------------------------------------------------

void setup() {
  Serial.begin(SERIAL_BAUD);
  for (int k = 0; k < KEY_COUNT; k++) {
    pinMode(KEY_PINS[k], INPUT_PULLUP);
    attachInterruptArg(digitalPinToInterrupt(KEY_PINS[k]), onKey, (void *)(intptr_t)k, FALLING);
  }
  memset(prevFrame, 0, sizeof prevFrame);

  epd::begin(EPD_CHIP_SELECT);
  Serial.printf("R2CLOCK HELLO %s chip=%s\n", FW_VERSION, epd::chipName());

  renderWaiting();
  forceFull = true;
  pushFrame();
  forceRedraw = false;
  sendSyncRequest();
}

static void handleKeys() {
  noInterrupts();
  uint32_t pressed = keyPressed;
  keyPressed = 0;
  interrupts();
  for (int k = 0; k < KEY_COUNT; k++) {
    if (!(pressed & (1u << k))) continue;
    Serial.printf("R2CLOCK KEY %s\n", KEY_NAMES[k]);
    if (k == KEY_MENU || k == KEY_EXIT) {
      screen = (screen + 1) % SCREEN_COUNT;  // carousel
      forceRedraw = true;
    } else if (k == KEY_UP || k == KEY_DOWN) {
      keyHoldStart[k] = keyLastRepeat[k] = millis();  // the host changes the volume
    }
    // KEY_OK (dial press): the host toggles mute.
  }

  // Holding the dial up/down repeats the volume step.
  uint32_t now = millis();
  for (int k : {KEY_UP, KEY_DOWN}) {
    if (!keyHoldStart[k]) continue;
    if (digitalRead(KEY_PINS[k]) != LOW) {
      keyHoldStart[k] = 0;
    } else if (now - keyHoldStart[k] > 400 && now - keyLastRepeat[k] >= 150) {
      keyLastRepeat[k] = now;
      Serial.printf("R2CLOCK KEY %s\n", KEY_NAMES[k]);
    }
  }
}

void loop() {
  pollSerial();
  handleKeys();

  // Ask the computer for the time.
  uint32_t now = millis();
  uint32_t since = now - lastRequestMs;
  if (!synced) {
    if (since >= UNSYNCED_REQUEST_MS) sendSyncRequest();
  } else if (requestPending) {
    if (since >= RETRY_REQUEST_MS) sendSyncRequest();
  } else if (since >= syncIntervalS * 1000UL) {
    sendSyncRequest();
  }

  // Lost the computer (unplugged, or the KVM switched away)?
  if (hostConnected && now - hostSeenMs > HOST_TIMEOUT_MS) {
    hostConnected = false;
    forceRedraw = true;
  }

  // Pop-ups take over the screen for a few seconds.
  if (popupDirty || popupShowing) {
    if (popupDirty) {
      if (millis() - popupRxMs >= popupSettleMs) {
        if (popupKind == POPUP_VOLUME) renderVolume();
        else renderHostPopup();
        pushFrame();
        popupDirty = false;
        popupShowing = true;
        popupShownMs = millis();
      }
      delay(20);
      return;
    }
    if (millis() - popupShownMs < POPUP_SHOW_MS) {
      delay(20);
      return;
    }
    popupShowing = false;  // pop-up finished: put the previous screen back
    forceRedraw = true;
  }

  if (screen == SCREEN_STATS || screen == SCREEN_PROCS) {
    if (forceRedraw || now - lastStatsDrawMs >= STATS_REFRESH_S * 1000UL) {
      if (screen == SCREEN_STATS) renderStats();
      else renderProcs();
      pushFrame();
      lastStatsDrawMs = millis();
      forceRedraw = false;
    }
  } else if (synced) {
    // Clock: redraw when the minute changes.
    int64_t localS = nowEpochMs() / 1000 + tzOffsetS;
    int64_t minute = localS / 60;
    if (minute != lastDrawnMinute || forceRedraw) {
      time_t lt = (time_t)localS;
      struct tm t;
      gmtime_r(&lt, &t);
      renderClock(t);
      pushFrame();
      lastDrawnMinute = minute;
      forceRedraw = false;
    }
  } else if (forceRedraw) {
    renderWaiting();
    pushFrame();
    forceRedraw = false;
  }

  delay(20);
}
