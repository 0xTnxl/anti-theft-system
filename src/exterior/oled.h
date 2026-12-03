// Minimal SSD1306 128x32 I2C driver with a 5x7 font.
// commit() only touches the bus when the frame changed, because every I2C
// transfer also resets the RC522 (GPIO22 is OLED SCL and RC522 RST).
#pragma once
#include <stdint.h>

#include "config_exterior.h"

class Oled {
public:
    static constexpr int W = 128;
    static constexpr int H = OLED_ROWS;
    static constexpr int TEXT_Y = (H - 32) / 2;   // 32-row layouts are centred

    bool begin(uint8_t sda, uint8_t scl, uint8_t addr, uint32_t hz, bool flip);
    void clear();
    void text(int x, int y, const char* s, uint8_t scale = 1);
    void textCentered(int y, const char* s, uint8_t scale = 1);
    static int textWidth(const char* s, uint8_t scale = 1);
    void fillRect(int x, int y, int w, int h, bool on);
    // Full-screen QR code at 1 pixel per module (version 3 = 29 x 29 at most).
    // style bit 0: inverted (lit modules, dark panel as the quiet zone)
    // style bit 1: compact Zend link (version 2 = 25 x 25, 3-module border)
    bool qr(const char* text, uint8_t style, int* sizeOut = nullptr);
    void qrDump();                    // last QR as 0/1 rows on Serial (to decode on a PC)
    void setContrast(uint8_t c);      // 0x8F normal; lower = less glow for cameras
    uint8_t contrast() const { return contrast_; }

    bool commit();            // returns true if an I2C transfer happened
    void power(bool on);
    void invert(bool on);     // whole panel inverted (one command, no redraw)
    bool isOn() const { return on_; }
    bool present() const { return present_; }
    uint32_t lastBusMs() const { return lastBusMs_; }
    // Column of the first visible pixel: 0 for SSD1306, 2 for SH1106 (OLED_COL_OFFSET).
    void setColumnOffset(uint8_t c) { colOffset_ = c; sentValid_ = false; }
    void forceRedraw() { sentValid_ = false; }
    uint32_t writeErrors() const { return writeErrors_; }   // I2C writes not acknowledged
    // Called between I2C transfers in commit(), so the keypad keeps being scanned
    // while the screen is redrawn.
    void setIdleHook(void (*hook)()) { idle_ = hook; }
    // Resends the controller setup and the whole frame (clears glitches).
    void repair();
    uint32_t lastCommitMs() const { return lastCommitMs_; }   // duration of the last redraw

private:
    void cmds(const uint8_t* c, uint8_t n);
    void sendInit(bool displayOffFirst);
    void pixel(int x, int y);

    uint8_t addr_ = 0x3C;
    bool present_ = false;
    bool on_ = false;
    bool sentValid_ = false;
    uint32_t lastBusMs_ = 0;
    uint8_t colOffset_ = 0;
    uint32_t writeErrors_ = 0;
    void (*idle_)() = nullptr;
    uint32_t lastCommitMs_ = 0;
    bool flip_ = false;
    uint8_t contrast_ = 0x8F;
    bool qrEncode(const char* text, bool compact);
    uint8_t buf_[W * H / 8] = {};
    uint8_t sent_[W * H / 8] = {};
};
