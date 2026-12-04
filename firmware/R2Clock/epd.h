#pragma once
#include <Arduino.h>

#define EPD_CHIP_AUTO 0
#define EPD_CHIP_SSD1680 1
#define EPD_CHIP_JD79661 2

namespace epd {

// The frame buffer layout matches the panel RAM: 250 rows of 16 bytes
// (128 bits, of which 122 are visible). Bit = 1 means black.
constexpr int ROW_BYTES = 16;
constexpr int ROWS = 250;
constexpr int BUF_BYTES = ROW_BYTES * ROWS;  // 4000

// Power the panel, detect or select the chip, initialise it, clear to white.
int begin(int forcedChip);

// Show `frame`. `prev` is the frame now on screen; partial refreshes need it.
// `full` = true requests a full (flashing, ghost-free) refresh.
void show(const uint8_t *frame, const uint8_t *prev, bool full);

// True if this chip supports flicker-free partial refresh with the current config.
bool partialSupported();

const char *chipName();

}  // namespace epd
