#include "oled.h"

#include <qrcode.h>

#include <Arduino.h>
#include <Wire.h>
#include <string.h>

#include "font5x7.h"

bool Oled::begin(uint8_t sda, uint8_t scl, uint8_t addr, uint32_t hz, bool flip) {
    addr_ = addr;
    Wire.begin(sda, scl, hz);
    // Default is 50 ms per transfer. With a bad SCL contact every failed transfer
    // waited that long, freezing the keypad. A good transfer takes about 3 ms.
    Wire.setTimeOut(10);
    // The module may still be powering up right after boot: probe a few times.
    present_ = false;
    for (int i = 0; i < 5 && !present_; i++) {
        if (i) delay(100);
        Wire.beginTransmission(addr_);
        present_ = Wire.endTransmission() == 0;
    }
    lastBusMs_ = millis();
    if (!present_) return false;
    flip_ = flip;
    sendInit(true);
    on_ = true;
    sentValid_ = false;
    clear();
    commit();
    return true;
}

// Full controller setup. A supply dip or a garbled transfer can leave the panel
// with wrong settings (shifted, mirrored, dim); repair() sends this again.
void Oled::sendInit(bool displayOffFirst) {
    const bool flip = flip_;
    const uint8_t off = 0xAE;
    if (displayOffFirst) cmds(&off, 1);
    const uint8_t init[] = {
        0xD5, 0x80,            // clock divide
        0xA8, (uint8_t)(H - 1),   // multiplex = rows
        0xD3, 0x00,            // display offset
        0x40,                  // start line 0
        0x8D, 0x14,            // charge pump on
        0x20, 0x02,            // page addressing (SH1106 only has this mode)
        (uint8_t)(flip ? 0xA0 : 0xA1),   // segment remap
        (uint8_t)(flip ? 0xC0 : 0xC8),   // COM scan direction
        0xDA, (uint8_t)(H == 64 ? 0x12 : 0x02),   // COM pins: 0x12 for 128x64, 0x02 for 128x32
        0x81, contrast_,       // contrast (setContrast)
        0xD9, 0xF1,            // pre-charge
        0xDB, 0x40,            // VCOMH
        0xA4,                  // show RAM
        0xA6,                  // normal (not inverted)
        0x2E,                  // no scroll
        0xAF,                  // display on
    };
    cmds(init, sizeof(init));
}

void Oled::invert(bool on) {
    if (!present_ || !on_) return;
    const uint8_t c = on ? 0xA7 : 0xA6;
    cmds(&c, 1);
}

void Oled::repair() {
    if (!present_ || !on_) return;
    sendInit(false);       // no display-off first, so the screen does not blink
    sentValid_ = false;    // next commit() resends every page
    commit();
}

void Oled::cmds(const uint8_t* c, uint8_t n) {
    Wire.beginTransmission(addr_);
    Wire.write((uint8_t)0x00);
    Wire.write(c, n);
    if (Wire.endTransmission() != 0) writeErrors_++;
    lastBusMs_ = millis();
}

void Oled::clear() { memset(buf_, 0, sizeof(buf_)); }

void Oled::fillRect(int x, int y, int w, int h, bool on) {
    for (int yy = y; yy < y + h; yy++)
        for (int xx = x; xx < x + w; xx++) {
            if (xx < 0 || xx >= W || yy < 0 || yy >= H) continue;
            const uint8_t bit = (uint8_t)(1 << (yy & 7));
            if (on) buf_[xx + (yy / 8) * W] |= bit;
            else buf_[xx + (yy / 8) * W] &= (uint8_t)~bit;
        }
}

// QR codes through the encoder inside ESP-IDF's qrcode component (nayuki
// qrcodegen). Its header isn't shipped, so the few functions used are declared here.
extern "C" {
enum qrcodegen_Ecc { qrcodegen_Ecc_LOW = 0 };
enum qrcodegen_Mask { qrcodegen_Mask_AUTO = -1 };
enum qrcodegen_Mode { qrcodegen_Mode_ALPHANUMERIC = 0x2, qrcodegen_Mode_BYTE = 0x4 };
struct qrcodegen_Segment {
    enum qrcodegen_Mode mode;
    int numChars;
    uint8_t* data;
    int bitLength;
};
bool qrcodegen_encodeSegmentsAdvanced(const struct qrcodegen_Segment segs[], size_t len, enum qrcodegen_Ecc ecl,
                                      int minVersion, int maxVersion, enum qrcodegen_Mask mask, bool boostEcl,
                                      uint8_t tempBuffer[], uint8_t qrcode[]);
struct qrcodegen_Segment qrcodegen_makeBytes(const uint8_t data[], size_t len, uint8_t buf[]);
struct qrcodegen_Segment qrcodegen_makeAlphanumeric(const char* text, uint8_t buf[]);
int qrcodegen_getSize(const uint8_t qrcode[]);
bool qrcodegen_getModule(const uint8_t qrcode[], int x, int y);
}

namespace {
constexpr int QR_MAX_VER = 3;                                     // 29 modules: all that fits 32 rows
constexpr size_t QR_BUF = ((QR_MAX_VER * 4 + 17) * (QR_MAX_VER * 4 + 17) + 7) / 8 + 1;
uint8_t gQr[QR_BUF], gQrTmp[QR_BUF];
}  // namespace

// Compact: "https://app.usezend.app/a/zl_x" -> "HTTP://APP.USEZEND.APP/" as an
// alphanumeric segment (scheme and host don't care about case) + the path as
// bytes. That fits version 2 (25 modules) instead of 3 (29), leaving a 3-module
// border. http is fine: every .app name is HTTPS-only in browsers (HSTS preload).
bool Oled::qrEncode(const char* text, bool compact) {
    uint8_t segBuf[2][64];
    qrcodegen_Segment segs[2];
    size_t n = 0;
    const char* host = "https://app.usezend.app/";
    if (compact && !strncmp(text, host, strlen(host)) && strlen(text) - strlen(host) < sizeof(segBuf[1])) {
        segs[n++] = qrcodegen_makeAlphanumeric("HTTP://APP.USEZEND.APP/", segBuf[0]);
        const char* path = text + strlen(host);
        segs[n++] = qrcodegen_makeBytes((const uint8_t*)path, strlen(path), segBuf[1]);
    } else {
        if (strlen(text) > sizeof(segBuf[0])) return false;
        segs[n++] = qrcodegen_makeBytes((const uint8_t*)text, strlen(text), segBuf[0]);
    }
    return qrcodegen_encodeSegmentsAdvanced(segs, n, qrcodegen_Ecc_LOW, 1, QR_MAX_VER, qrcodegen_Mask_AUTO, false,
                                            gQrTmp, gQr);
}

// Full screen, nothing else on it. Style bit 0: inverted (lit modules on the
// dark screen, so the whole dark panel is the quiet zone). Bit 1: compact.
bool Oled::qr(const char* text, uint8_t style, int* sizeOut) {
    if (!qrEncode(text, style & 2)) return false;
    const int n = qrcodegen_getSize(gQr);
    if (sizeOut) *sizeOut = n;
    const int sc = H / (n + 2) >= 2 ? H / (n + 2) : 1;   // pixels per module
    if (n * sc > H) return false;
    const bool inv = style & 1;
    const int x0 = (W - n * sc) / 2, y0 = (H - n * sc) / 2;
    clear();
    if (!inv) fillRect(0, 0, W, H, true);   // the whole screen lit: widest quiet zone the panel allows
    for (int y = 0; y < n; y++)
        for (int x = 0; x < n; x++)
            if (qrcodegen_getModule(gQr, x, y) == inv) fillRect(x0 + x * sc, y0 + y * sc, sc, sc, inv);
    return true;
}

void Oled::qrDump() {
    const int n = qrcodegen_getSize(gQr);
    Serial.printf("QRDUMP %d\n", n);
    for (int y = 0; y < n; y++) {
        char row[64];
        for (int x = 0; x < n && x < 63; x++) row[x] = qrcodegen_getModule(gQr, x, y) ? '1' : '0';
        row[n < 63 ? n : 63] = 0;
        Serial.println(row);
    }
    Serial.println("QRDUMP end");
}

void Oled::setContrast(uint8_t c) {
    contrast_ = c;
    const uint8_t cmd[] = {0x81, c};
    if (present_) cmds(cmd, sizeof(cmd));
}

void Oled::pixel(int x, int y) {
    if (x < 0 || x >= W || y < 0 || y >= H) return;
    buf_[x + (y / 8) * W] |= (uint8_t)(1 << (y & 7));
}

int Oled::textWidth(const char* s, uint8_t scale) {
    int n = (int)strlen(s);
    return n == 0 ? 0 : (n * 6 - 1) * scale;
}

void Oled::text(int x, int y, const char* s, uint8_t scale) {
    y += TEXT_Y;
    if (scale == 0) scale = 1;
    for (; *s; s++, x += 6 * scale) {
        char c = *s;
        if (c < FONT_FIRST || c > FONT_LAST) c = '?';
        const uint8_t* g = FONT5X7[c - FONT_FIRST];
        for (int col = 0; col < 5; col++) {
            for (int row = 0; row < 7; row++) {
                if (!(g[col] >> row & 1)) continue;
                for (int dx = 0; dx < scale; dx++)
                    for (int dy = 0; dy < scale; dy++)
                        pixel(x + col * scale + dx, y + row * scale + dy);
            }
        }
    }
}

void Oled::textCentered(int y, const char* s, uint8_t scale) {
    text((W - textWidth(s, scale)) / 2, y, s, scale);
}

bool Oled::commit() {
    if (!present_ || !on_) return false;
    if (sentValid_ && memcmp(buf_, sent_, sizeof(buf_)) == 0) return false;
    const uint32_t t0 = millis();
    // Page by page with explicit column address: works on SSD1306 and SH1106
    // (SH1106 has 132 columns, the visible 128 start at column 2).
    // Only pages that changed are sent.
    for (uint8_t page = 0; page < H / 8; page++) {
        if (sentValid_ && memcmp(buf_ + page * W, sent_ + page * W, W) == 0) continue;
        if (idle_) idle_();
        const uint8_t pos[] = {(uint8_t)(0xB0 | page), (uint8_t)(0x00 | (colOffset_ & 0x0F)),
                               (uint8_t)(0x10 | (colOffset_ >> 4))};
        cmds(pos, sizeof(pos));
        for (int x = 0; x < W; x += 32) {
            Wire.beginTransmission(addr_);
            Wire.write((uint8_t)0x40);
            Wire.write(buf_ + page * W + x, 32);
            if (Wire.endTransmission() != 0) writeErrors_++;
            if (idle_) idle_();
        }
    }
    lastBusMs_ = millis();
    lastCommitMs_ = lastBusMs_ - t0;
    memcpy(sent_, buf_, sizeof(buf_));
    sentValid_ = true;
    return true;
}

void Oled::power(bool on) {
    if (!present_ || on == on_) return;
    const uint8_t c = on ? 0xAF : 0xAE;
    cmds(&c, 1);
    on_ = on;
    if (on) sentValid_ = false;   // force a full redraw
}
