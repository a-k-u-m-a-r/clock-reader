#pragma once
// ---------------------------------------------------------------------------
// R2 Clock configuration: Elecrow CrowPanel ESP32-S3 2.13" E-Paper HMI
// ---------------------------------------------------------------------------

// Display controller. Elecrow ships this board with one of two chips:
//   EPD_CHIP_AUTO     detect from the BUSY pin's idle level after reset (default)
//   EPD_CHIP_SSD1680  older boards
//   EPD_CHIP_JD79661  newer boards ("arduino-v1.2" examples)
#define EPD_CHIP_SELECT EPD_CHIP_AUTO

// Orientation fixes. MIRROR_X: text reads backwards (left-right mirror).
// MIRROR_Y: picture mirrored top-to-bottom. FLIP_180: picture upside down.
#define MIRROR_X 1
#define MIRROR_Y 0
#define FLIP_180 1

// Swap black and white. 1 = black text on a white background on this board.
#define INVERT_COLORS 1

// SSD1680: a partial refresh every minute (no flashing), then a full refresh
// every N updates to clear ghosting. Set it to 1 to use only full refreshes.
#define FULL_REFRESH_EVERY 30

// JD79661: Elecrow's own examples use only full refreshes, so that is the
// default here. Set this to 1 to try the faster "DU" partial waveform. If the
// minutes stop changing or the picture looks wrong, set it back to 0.
#define JD79661_EXPERIMENTAL_PARTIAL 0

// Time sync over USB serial.
#define SERIAL_BAUD 115200
#define DEFAULT_SYNC_INTERVAL_S 600   // the host may override this
#define UNSYNCED_REQUEST_MS 3000      // ask this often until the first sync
#define RETRY_REQUEST_MS 60000        // retry interval for an unanswered request

// ---- Pins (from Elecrow's example code) -----------------------------------
#define PIN_EPD_POWER 7   // HIGH = panel powered
#define PIN_EPD_SCK 12
#define PIN_EPD_MOSI 11
#define PIN_EPD_RES 10
#define PIN_EPD_DC 13
#define PIN_EPD_CS 14
#define PIN_EPD_BUSY 9

// Buttons (all active LOW). MENU and EXIT move the screen carousel
// (clock -> system -> top processes). The side dial controls the computer's
// volume: up/down (hold to repeat), press = mute. Every press is sent to the
// computer as "R2CLOCK KEY <name>"; r2clock_sync.py does the volume change.
#define PIN_KEY_MENU 2
#define PIN_KEY_EXIT 1
#define PIN_KEY_UP 6
#define PIN_KEY_DOWN 4
#define PIN_KEY_OK 5

// System stats screen (data comes from the computer over USB).
#define STATS_REFRESH_S 10   // redraw interval; on JD79661 each redraw flashes
#define STATS_STALE_S 15     // show "no data" if nothing arrives for this long
