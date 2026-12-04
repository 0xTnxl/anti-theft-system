// Exterior module: card + PIN entry terminal. Holds no credentials and has no
// way to command an unlock; it forwards what it reads to the interior.
//
// Shared pins on Rev B (docs/DESIGN.md 3.1):
//   GPIO23 = keypad C4 and RC522 MOSI -> CARD phase (SPI on) and PIN phase
//            (SPI off, keypad on) never overlap.
//   GPIO22 = OLED SCL and RC522 RST   -> every OLED transfer resets the RC522,
//            so it is re-initialised before the next card poll.
#include <Arduino.h>
#include <Preferences.h>
#include <SPI.h>
#include <esp_random.h>
#include <string.h>

#include "config_common.h"
#include "config_exterior.h"
#include "espnow_transport.h"
#include "keypad.h"
#include "mbedtls/platform_util.h"
#include "oled.h"
#include "protocol.h"
#include "rc522.h"
#include "secrets_guard.h"
#include "secure_link.h"

namespace {

enum class Ui : uint8_t { Linking, CardWait, PinEntry, Verifying, Result, Lockout, PayIdle, PayWait, PayQr, PayDoor };
enum class Phase : uint8_t { None, Card, Pin };
enum class Tone : uint8_t { Ok, Fail, Info };

slink::SecureLink gLink;
Keypad gKeypad;
Rc522 gRfid;
Oled gOled;

Ui gUi = Ui::Linking;
Phase gPhase = Phase::None;
bool gUiDirty = true;

// Link
uint32_t gLastRxMs = 0;
uint32_t gLastHsMs = 0;
bool gHsSent = false;
uint32_t gLastHbMs = 0;
uint32_t gSessionUpMs = 0;
bool gSessionConfirmed = false;   // interior has answered on a session (UI shows link up)
bool gAwaitConfirm = false;       // newest session not yet answered (HS3 may be lost)
proto::Status gStatus = {};

// Card / PIN (wiped as soon as they are sent)
uint8_t gUid[proto::UID_MAX];
uint8_t gUidLen = 0;
char gPin[proto::PIN_MAX];
uint8_t gPinLen = 0;
bool gKeyPressed = false;   // any key since the card was read (card + * lock rule)
bool gPinTooShort = false;

// ---- pay mode ----
uint32_t gPayAmount = 0;       // NGN, from the interior
char gPayUrl[proto::PAY_URL_MAX + 2] = "";
uint32_t gPayUntil = 0;        // QR valid until (millis)
uint32_t gPayStartMs = 0;
bool gPaidSawMove = false;     // the bolt left LOCKED after the payment
bool payMode() { return gStatus.flags & proto::STATUS_PAY_MODE; }
bool gPayTest = false;
uint8_t gQrStyle = PAY_QR_STYLE;
uint8_t gQrContrast = PAY_QR_CONTRAST;   // test build "qr": keep the QR up without the interior
uint32_t gLastKeyMs = 0;

// RFID
bool gRfidNeedsInit = true;
bool gRfidWarned = false;
uint32_t gLastRfidPollMs = 0;
uint32_t gCardCooldownUntil = 0;

// Verify / result / lockout
uint32_t gReqId = 0;
uint32_t gVerifyStartMs = 0;
uint32_t gResultUntil = 0;
char gResultLine1[22];
char gResultLine2[11];
Tone gResultTone = Tone::Info;
uint32_t gLockoutUntil = 0;

uint32_t gLastActivityMs = 0;

// Keys caught while the OLED is being redrawn (see keypadIdleHook).
char gKeyQueue[8];
uint8_t gKeyHead = 0, gKeyTail = 0;

// Console + "identify" (slow blink on the red LED and the DevKit's onboard LED).
constexpr uint8_t PIN_ONBOARD_LED = 2;   // DevKit V1 blue LED, not used on Rev B
char gTestLine[96];   // "qr <fee> <url> <secs>" is ~50 characters
uint8_t gTestLen = 0;
uint32_t gIdentifyUntil = 0;

void rng(uint8_t* b, size_t n) { esp_fill_random(b, n); }

void wipeCredentials() {
    mbedtls_platform_zeroize(gUid, sizeof(gUid));
    mbedtls_platform_zeroize(gPin, sizeof(gPin));
    gUidLen = 0;
    gPinLen = 0;
}

// ---- channel hunt (see config_exterior.h) ----
Preferences gPrefs;
uint8_t gHomeCh = ESPNOW_CHANNEL;   // last channel the interior answered on
uint8_t gTries = 0;                 // handshakes on the current channel without an answer

uint32_t handshakeRetryMs() { return espnow::channel() == gHomeCh && gTries < HUNT_HOME_TRIES ? HANDSHAKE_RETRY_MS : HUNT_STEP_MS; }

// Called before each handshake while there is no session.
void huntStep() {
    const uint8_t ch = espnow::channel();
    if (ch == gHomeCh ? gTries < HUNT_HOME_TRIES : gTries < 1) {
        gTries++;
        return;
    }
    const uint8_t next = ch >= 13 ? 1 : ch + 1;
    espnow::setChannel(next);
    gTries = 1;
    if (next == gHomeCh) Serial.printf("[link] no answer on channels 1-13, back to %u\n", next);
}

void huntFound() {
    gTries = 0;
    const uint8_t ch = espnow::channel();
    if (ch == gHomeCh) return;
    Serial.printf("[link] interior found on channel %u\n", ch);
    gHomeCh = ch;
    gPrefs.putUChar("ch", ch);
}

bool linkUp(uint32_t now) { return gLink.established(now) && gSessionConfirmed; }

// ---------------------------------------------------------------- phases ---

void setPhase(Phase p) {
    if (p == gPhase) return;
    if (gPhase == Phase::Card) {
        gRfid.antennaOff();
        SPI.end();
    } else if (gPhase == Phase::Pin) {
        gKeypad.end();
    }
    // All shared pins are released at this point.
    if (p == Phase::Card) {
        SPI.begin(PIN_SPI_SCK, PIN_SPI_MISO, PIN_SPI_MOSI, -1);
        gRfidNeedsInit = true;
    } else if (p == Phase::Pin) {
        gKeypad.begin();
    }
    gPhase = p;
}

// Serial event log for tools/flow_test.py. Never prints PIN digits or card UIDs.
const char* uiName(Ui ui) {
    static const char* n[] = {"Linking", "CardWait", "PinEntry", "Verifying", "Result", "Lockout",
                              "PayIdle", "PayWait",  "PayQr",    "PayDoor"};
    return n[(uint8_t)ui];
}

void setUi(Ui ui, uint32_t now) {
    if (ui != gUi) Serial.printf("[ui] %s -> %s\n", uiName(gUi), uiName(ui));
    if ((ui == Ui::PayQr) != (gUi == Ui::PayQr)) gOled.setContrast(ui == Ui::PayQr ? gQrContrast : 0x8F);
    gUi = ui;
    gUiDirty = true;
    gLastActivityMs = now;
    switch (ui) {
        case Ui::CardWait:
            setPhase(Phase::Card);
            gCardCooldownUntil = now + CARD_COOLDOWN_MS;
            break;
        case Ui::PinEntry:
        case Ui::PayIdle:   // pay mode: keypad only, the card reader stays off
        case Ui::PayWait:
        case Ui::PayQr:
        case Ui::PayDoor:
            setPhase(Phase::Pin);
            gKeyHead = gKeyTail = 0;
            break;
        default:
            setPhase(Phase::None);
            break;
    }
}

// --------------------------------------------------------------- display ---

// "NGN 1,500"
void feeText(char* out, size_t cap) {
    if (gPayAmount >= 1000)
        snprintf(out, cap, "NGN %lu,%03lu", (unsigned long)(gPayAmount / 1000), (unsigned long)(gPayAmount % 1000));
    else snprintf(out, cap, "NGN %lu", (unsigned long)gPayAmount);
}

// Big line if it fits the width, else small.
void fitLine(int x, int w, int y, const char* s) {
    const uint8_t sc = Oled::textWidth(s, 2) <= w ? 2 : 1;
    gOled.text(x + (w - Oled::textWidth(s, sc)) / 2, sc == 2 ? y : y + 4, s, sc);
}

// Live screen after a payment, from the interior's lock state.
void renderPayDoor() {
    const char *top = "PAID, THANK YOU", *big = "OPENING";
    const bool open = gStatus.flags & proto::STATUS_DOOR_OPEN;
    switch (gStatus.lock) {
        case proto::LOCK_HOLDING: top = "UNLOCKED"; big = "PUSH DOOR"; break;
        case proto::LOCK_RELEASING:
        case proto::LOCK_UNLOCKED:
            top = open ? "COME IN" : "DOOR CLOSED";
            big = open ? "WELCOME" : "LOCKING";
            break;
        case proto::LOCK_LOCKING: top = "THANK YOU"; big = "LOCKING"; break;
        case proto::LOCK_LOCKED: if (gPaidSawMove) { top = "THANK YOU"; big = "LOCKED"; } break;
        case proto::LOCK_FAULT: top = "LOCK PROBLEM"; big = "SORRY"; break;
        default: break;
    }
    gOled.textCentered(0, top);
    fitLine(0, Oled::W, 14, big);
}

void render(uint32_t now) {
    if (!gUiDirty && gUi != Ui::Lockout) return;
    gUiDirty = false;
    char line[24];
    gOled.clear();
    switch (gUi) {
        case Ui::Linking:
            gOled.textCentered(0, "DOOR LOCK");
            gOled.textCentered(16, "CONNECTING", 1);
            break;
        case Ui::CardWait: {
            const char* top = "LOCKED";
            if (gStatus.alarm != proto::ALARM_NONE) top = "!! ALARM !!";
            else if (gStatus.flags & proto::STATUS_ENROLL) top = "ENROLL MODE";
            else if (gStatus.flags & proto::STATUS_PHONE_PIN) top = "PHONE PIN READY";
            else if (gStatus.lock == proto::LOCK_FAULT) top = "LOCK FAULT";
            else if (gStatus.lock == proto::LOCK_UNLOCKED) top = "UNLOCKED  CARD+* LOCK";
            else if (gStatus.lock == proto::LOCK_HOLDING) top = "PUSH DOOR OPEN";
            else if (gStatus.lock == proto::LOCK_UNLOCKING || gStatus.lock == proto::LOCK_RELEASING) top = "UNLOCKING";
            else if (gStatus.lock == proto::LOCK_LOCKING) top = "LOCKING";
            else if (gStatus.lock == proto::LOCK_UNKNOWN) top = "BOLT POSITION ?";
            gOled.textCentered(0, top);
            gOled.textCentered(14, "TAP CARD", 2);
            break;
        }
        case Ui::PinEntry: {
            gOled.textCentered(0, gPinTooShort ? "MIN 4 DIGITS" : gPinLen ? "ENTER PIN  # = OK" : (gStatus.flags & proto::STATUS_PHONE_PIN) ? "# = PHONE PIN  * = LOCK" : "PIN + #   or * = LOCK");
            uint8_t i = 0;
            for (; i < gPinLen && i < sizeof(line) - 1; i++) line[i] = '*';
            line[i] = 0;
            gOled.textCentered(14, gPinLen ? line : "_", 2);
            break;
        }
        case Ui::Verifying:
            gOled.textCentered(10, "CHECKING", 2);
            break;
        case Ui::Result:
            gOled.textCentered(0, gResultLine1);
            gOled.textCentered(14, gResultLine2, 2);
            break;
        case Ui::PayIdle: {
            const char* top = "PAY TO ENTER";
            if (gStatus.alarm != proto::ALARM_NONE) top = "!! ALARM !!";
            else if (gStatus.lock == proto::LOCK_FAULT) top = "OUT OF ORDER";
            else if (gStatus.lock != proto::LOCK_LOCKED) top = "PLEASE WAIT";
            gOled.textCentered(0, top);
            feeText(line, sizeof(line));
            if (gPayAmount) fitLine(0, Oled::W, 10, line);
            gOled.textCentered(25, "PRESS # TO PAY");
            break;
        }
        case Ui::PayWait:
            gOled.textCentered(0, "ONE MOMENT");
            gOled.textCentered(12, "GETTING CODE", 1);
            gOled.textCentered(25, "* = BACK");
            break;
        case Ui::PayQr:
            if (!gOled.qr(gPayUrl, gQrStyle)) gOled.textCentered(10, "CODE ERROR", 2);
            break;
        case Ui::PayDoor:
            renderPayDoor();
            break;
        case Ui::Lockout: {
            const uint32_t left = gLockoutUntil > now ? (gLockoutUntil - now + 999) / 1000 : 0;
            snprintf(line, sizeof(line), "%02lu:%02lu", (unsigned long)(left / 60),
                     (unsigned long)(left % 60));
            gOled.textCentered(0, "LOCKED OUT");
            gOled.textCentered(14, line, 2);
            break;
        }
    }
    if (!gOled.isOn()) gOled.power(true);
    if (gOled.commit() && gOled.lastCommitMs() > 40)
        Serial.printf("[oled] slow redraw: %lu ms (I2C errors so far %lu)\n",
                      (unsigned long)gOled.lastCommitMs(), (unsigned long)gOled.writeErrors());
}

// ---------------------------------------------------------------- buzzer ---
// Non-blocking tone patterns on GPIO16. While a pattern plays the buzzer owns
// the pin (LEDC tone), afterwards it goes back to the red LED.
struct Step {
    uint16_t hz;   // 0 = silence
    uint16_t ms;
};
// Tones stay near the piezo's resonance (BUZZER_HZ) because that is where it is
// loud; patterns are told apart by rhythm rather than by pitch.
const Step BEEP_GRANTED[] = {{BUZZER_HZ, 90}, {0, 70}, {BUZZER_HZ, 160}};
const Step BEEP_DENIED[] = {{BUZZER_LOW_HZ, 700}};
const Step BEEP_LOCKOUT[] = {{BUZZER_LOW_HZ, 250}, {0, 120}, {BUZZER_LOW_HZ, 250}, {0, 120}, {BUZZER_LOW_HZ, 250}};
const Step BEEP_TAMPER[] = {{BUZZER_HZ, 250}, {BUZZER_LOW_HZ, 250}};   // repeats while the alarm is new
const Step BEEP_INFO[] = {{BUZZER_HZ, 60}};
// Jingle Bells, half the chorus (8 bars, about 6.5 s): the opening line, then
// the closing line, which ends on the home note. Each note is NT(pitch,
// length in eighths); a short silence before the next note keeps repeated
// notes apart. Pitches are octave 6 (C6 = 1047 Hz); TUNE_OCTAVE_UP doubles
// them, which is louder on most piezos but sounds thinner.
constexpr uint16_t TUNE_MUL = TUNE_OCTAVE_UP ? 2 : 1;
constexpr uint16_t N_C = 1047 * TUNE_MUL, N_D = 1175 * TUNE_MUL, N_E = 1319 * TUNE_MUL, N_F = 1397 * TUNE_MUL, N_G = 1568 * TUNE_MUL;
constexpr uint16_t EIGHTH = TUNE_EIGHTH_MS, GAP = 25;
#define NT(hz, e) {hz, (uint16_t)((e) * EIGHTH - GAP)}, {0, GAP}
const Step TUNE_WELCOME[] = {
    // Jingle bells, jingle bells, jingle all the way
    NT(N_E, 2), NT(N_E, 2), NT(N_E, 4),
    NT(N_E, 2), NT(N_E, 2), NT(N_E, 4),
    NT(N_E, 2), NT(N_G, 2), NT(N_C, 3), NT(N_D, 1),
    NT(N_E, 8),
    // Oh what fun it is to ride in a one-horse open sleigh
    NT(N_F, 2), NT(N_F, 2), NT(N_F, 3), NT(N_F, 1),
    NT(N_F, 2), NT(N_E, 2), NT(N_E, 2), NT(N_E, 1), NT(N_E, 1),
    NT(N_G, 2), NT(N_G, 2), NT(N_F, 2), NT(N_D, 2),
    NT(N_C, 8),
};
#undef NT
static_assert(sizeof(TUNE_WELCOME) / sizeof(TUNE_WELCOME[0]) <= 255, "pattern too long for the buzzer engine");

const Step* gPat = nullptr;
uint8_t gPatLen = 0, gPatIdx = 0;
uint32_t gPatStepMs = 0;
bool gPatLoop = false;
uint32_t gTamperUntil = 0;
bool gBuzzerOwnsPin = false;

void buzzerTone(uint16_t hz) {
    if (BUZZER_ACTIVE) {
        digitalWrite(PIN_BUZZER, hz ? HIGH : LOW);
        return;
    }
    if (!gBuzzerOwnsPin) {
        ledcAttachPin(PIN_BUZZER, BUZZER_LEDC_CH);
        gBuzzerOwnsPin = true;
    }
    ledcWriteTone(BUZZER_LEDC_CH, hz);
}

void buzzerRelease() {
    if (gBuzzerOwnsPin) {
        ledcWriteTone(BUZZER_LEDC_CH, 0);
        ledcDetachPin(PIN_BUZZER);
        pinMode(PIN_BUZZER, OUTPUT);
        gpio_set_drive_capability((gpio_num_t)PIN_BUZZER, GPIO_DRIVE_CAP_3);
        gBuzzerOwnsPin = false;
    }
    digitalWrite(PIN_BUZZER, LOW);
}

template <size_t N>
void play(const Step (&pat)[N], bool loop = false) {
    if (!BUZZER_ENABLED) return;
    gPat = pat;
    gPatLen = N;
    gPatIdx = 0;
    gPatLoop = loop;
    gPatStepMs = millis();
    buzzerTone(pat[0].hz);
}

void stopBuzzer() {
    gPat = nullptr;
    buzzerRelease();
}

bool buzzerBusy() { return gPat != nullptr; }

void serviceBuzzer(uint32_t now) {
    if (gPatLoop && (int32_t)(now - gTamperUntil) >= 0) stopBuzzer();
    if (!gPat || now - gPatStepMs < gPat[gPatIdx].ms) return;
    gPatStepMs = now;
    if (++gPatIdx >= gPatLen) {
        if (!gPatLoop) {
            stopBuzzer();
            return;
        }
        gPatIdx = 0;
    }
    buzzerTone(gPat[gPatIdx].hz);
}

void updateLeds(uint32_t now) {
    const bool blinkFast = (now / 125) & 1;
    const bool blinkSlow = (now / 500) & 1;
    // Blue: tap a card (steady), in use (PIN, checking, paying), connecting (slow blink).
    // Green: accepted / paid. Red: denied or failed.
    bool g = false, y = false, r = false;   // y = the blue LED (GPIO17)
    switch (gUi) {
        case Ui::Linking: y = blinkSlow; break;
        case Ui::CardWait: y = true; break;
        case Ui::PinEntry:
        case Ui::Verifying: y = true; break;
        case Ui::Result:
            g = gResultTone == Tone::Ok;
            r = gResultTone == Tone::Fail;
            y = gResultTone == Tone::Info;
            break;
        case Ui::Lockout: r = blinkSlow; break;
        case Ui::PayIdle: y = true; break;
        case Ui::PayWait: y = true; break;
        case Ui::PayQr: y = (int32_t)(gPayUntil - now) < 20000 ? blinkFast : blinkSlow; break;   // fast: under 20 s left
        case Ui::PayDoor: g = true; break;
    }
    if (gStatus.alarm != proto::ALARM_NONE && gUi != Ui::Result) r = blinkFast;
    const bool ident = (int32_t)(gIdentifyUntil - now) > 0;
    if (ident) {
        g = y = false;
        r = blinkSlow;
    }
    digitalWrite(PIN_ONBOARD_LED, ident && blinkSlow);
    digitalWrite(PIN_LED_GREEN, g);
    digitalWrite(PIN_LED_BLUE, y);
    // GPIO16 is shared with the buzzer: leave it alone while a tone plays. An
    // active buzzer would sound on any steady HIGH, so then red stays off.
    if (!buzzerBusy()) digitalWrite(PIN_LED_RED, BUZZER_ACTIVE ? LOW : r);
}

void showResult(const char* l1, const char* l2, Tone tone, uint32_t ms, uint32_t now) {
    strncpy(gResultLine1, l1, sizeof(gResultLine1) - 1);
    gResultLine1[sizeof(gResultLine1) - 1] = 0;
    strncpy(gResultLine2, l2, sizeof(gResultLine2) - 1);
    gResultLine2[sizeof(gResultLine2) - 1] = 0;
    gResultTone = tone;
    gResultUntil = now + ms;
    setUi(Ui::Result, now);
}

// ------------------------------------------------------------------ link ---

void sendMsg(uint8_t type, const void* payload, size_t len, uint32_t now) {
    uint8_t frame[slink::MAX_FRAME];
    const size_t n = gLink.seal(type, payload, len, frame, sizeof(frame), now);
    if (n) espnow::send(frame, n);
}

void sendHeartbeat(uint32_t now) {
    proto::Heartbeat hb = {};
    hb.uptimeS = now / 1000;
    hb.extState = (uint8_t)gUi;
    sendMsg(proto::HEARTBEAT, &hb, sizeof(hb), now);
    gLastHbMs = now;
}

const char* codeName(uint8_t c) {
    static const char* names[] = {"?",           "GRANTED",   "DENIED",       "LOCKED_OUT",
                                  "FAULT",       "BUSY",      "ENROLL_AGAIN", "ENROLL_OK",
                                  "ENROLL_FAIL", "LOCKING",   "LOCK_REFUSED", "PIN_SET",
                                  "PAY_MODE"};
    return c < 13 ? names[c] : "?";
}

void onAuthResult(const proto::AuthResult& r, uint32_t now) {
    if (gUi != Ui::Verifying || r.reqId != gReqId) return;
    Serial.printf("[auth] result %s attempts_left=%u lockout=%us\n", codeName(r.code),
                  r.attemptsLeft, r.lockoutS);
    char buf[22];
    switch (r.code) {
        case proto::AUTH_GRANTED:
            if (WELCOME_TUNE) play(TUNE_WELCOME);
            else play(BEEP_GRANTED);
            showResult("ACCESS GRANTED", "WELCOME", Tone::Ok, RESULT_OK_MS, now);
            break;
        case proto::AUTH_DENIED:
            play(BEEP_DENIED);
            snprintf(buf, sizeof(buf), "%u TRIES LEFT", r.attemptsLeft);
            showResult(buf, "DENIED", Tone::Fail, RESULT_FAIL_MS, now);
            break;
        case proto::AUTH_LOCKED_OUT:
            play(BEEP_LOCKOUT);
            gLockoutUntil = now + (uint32_t)r.lockoutS * 1000;
            setUi(Ui::Lockout, now);
            break;
        case proto::AUTH_BUSY:
            showResult("TRY AGAIN", "BUSY", Tone::Info, RESULT_FAIL_MS, now);
            break;
        case proto::AUTH_ENROLL_AGAIN:
            play(BEEP_INFO);
            showResult("SAME CARD + PIN", "REPEAT", Tone::Info, RESULT_OK_MS, now);
            break;
        case proto::AUTH_ENROLL_OK:
            play(BEEP_GRANTED);
            showResult("CARD ENROLLED", "SAVED", Tone::Ok, RESULT_OK_MS, now);
            break;
        case proto::AUTH_ENROLL_FAIL:
            play(BEEP_DENIED);
            showResult("ENROLL FAILED", "ERROR", Tone::Fail, RESULT_FAIL_MS, now);
            break;
        case proto::AUTH_LOCKING:
            play(BEEP_GRANTED);
            showResult("LOCKING DOOR", "LOCKED", Tone::Ok, RESULT_OK_MS, now);
            break;
        case proto::AUTH_LOCK_REFUSED:
            play(BEEP_DENIED);
            showResult(r.attemptsLeft == proto::REFUSE_DOOR_OPEN ? "CLOSE THE DOOR" : "BOLT IS MOVING",
                       "NOT LOCKED", Tone::Fail, RESULT_FAIL_MS, now);
            break;
        case proto::AUTH_PIN_SET:
            play(BEEP_GRANTED);
            showResult("SHARED PIN CHANGED", "SAVED", Tone::Ok, RESULT_OK_MS, now);
            break;
        case proto::AUTH_PAY_MODE:
            play(BEEP_INFO);
            showResult("PAY MODE: NO CARDS", "PRESS #", Tone::Info, RESULT_FAIL_MS, now);
            break;
        default:
            showResult("LOCK FAULT", "FAULT", Tone::Fail, RESULT_FAIL_MS, now);
            break;
    }
}

Ui homeUi() { return payMode() ? Ui::PayIdle : Ui::CardWait; }

void onPayInfo(const proto::PayInfo& p, uint32_t now) {
    gPayAmount = p.amountNgn;
    const bool asking = gUi == Ui::PayWait || gUi == Ui::PayQr;
    Serial.printf("[pay] info state=%u secs=%u\n", p.state, p.secsLeft);
    switch (p.state) {
        case proto::PAY_IDLE:
        case proto::PAY_GETTING:
            if (gUi == Ui::PayIdle) gUiDirty = true;
            break;
        case proto::PAY_SHOW:
            if (!asking || !p.urlLen || p.urlLen > proto::PAY_URL_MAX) break;
            memcpy(gPayUrl, p.url, p.urlLen);
            gPayUrl[p.urlLen] = 0;
            gPayUntil = now + (uint32_t)p.secsLeft * 1000;
            play(BEEP_INFO);
            setUi(Ui::PayQr, now);
            break;
        case proto::PAY_PAID:   // from any screen: the payment is real (checked by the interior)
            gPaidSawMove = gStatus.lock != proto::LOCK_LOCKED;
            gPayStartMs = now;
            gPayUntil = 0;   // reused below as the "LOCKED" timer
            if (WELCOME_TUNE) play(TUNE_WELCOME);
            else play(BEEP_GRANTED);
            setUi(Ui::PayDoor, now);
            break;
        default: {
            if (!asking) break;
            const char* l1 = p.state == proto::PAY_OFFLINE ? "PAYMENTS OFFLINE"
                           : p.state == proto::PAY_BUSY    ? "DOOR IN USE"
                           : p.state == proto::PAY_ALARM   ? "ALARM IS ON"
                           : p.state == proto::PAY_EXPIRED ? "CODE EXPIRED"
                                                           : "CAN'T TAKE PAYMENT";
            play(BEEP_DENIED);
            showResult(l1, p.state == proto::PAY_BUSY ? "WAIT" : p.state == proto::PAY_EXPIRED ? "PRESS #" : "SORRY",
                       Tone::Fail, PAY_MSG_MS, now);
            break;
        }
    }
}

void onMessage(const slink::RxResult& r, uint32_t now) {
    if (r.payloadLen != proto::payloadSize(r.type)) return;
    gLastRxMs = now;
    switch (r.type) {
        case proto::STATUS: {
            proto::Status s;
            memcpy(&s, r.payload, sizeof(s));
            if (gAwaitConfirm) {
                Serial.println("[link] session confirmed");
                huntFound();
            }
            gSessionConfirmed = true;
            gAwaitConfirm = false;
            if (memcmp(&s, &gStatus, sizeof(s)) != 0) {
                Serial.printf("[status] lock=%u alarm=%u flags=0x%02X\n", s.lock, s.alarm, s.flags);
                // Tamper notification: interior raised an alarm (forced door, vibration,
                // motion, link or RF tamper, bolt tamper). Cleared alarm stops it.
                if (s.alarm != proto::ALARM_NONE && gStatus.alarm == proto::ALARM_NONE &&
                    s.alarm != proto::ALARM_INTRUSION) {   // vibration: follows STATUS_SHAKING instead
                    Serial.printf("[buzzer] tamper alarm %u\n", s.alarm);
                    gTamperUntil = millis() + TAMPER_BEEP_MS;
                    play(BEEP_TAMPER, true);
                } else if (s.alarm == proto::ALARM_NONE && gStatus.alarm != proto::ALARM_NONE && gPatLoop) {
                    stopBuzzer();
                }
                const bool wasPay = gStatus.flags & proto::STATUS_PAY_MODE;
                if (gStatus.lock == proto::LOCK_LOCKED && s.lock != proto::LOCK_LOCKED) gPaidSawMove = true;
                gStatus = s;
                if (gUi == Ui::CardWait || gUi == Ui::PayIdle || gUi == Ui::PayDoor) gUiDirty = true;
                if (wasPay != payMode()) {
                    Serial.printf("[ui] %s mode\n", payMode() ? "PAY" : "HOME");
                    if (gUi == Ui::CardWait || gUi == Ui::PinEntry || gUi == Ui::PayIdle || gUi == Ui::PayWait ||
                        gUi == Ui::PayQr || gUi == Ui::PayDoor) {
                        wipeCredentials();
                        setUi(payMode() ? Ui::PayIdle : Ui::CardWait, now);
                    }
                }
            }
            break;
        }
        case proto::AUTH_RESULT: {
            proto::AuthResult a;
            memcpy(&a, r.payload, sizeof(a));
            onAuthResult(a, now);
            break;
        }
        case proto::PAY_INFO: {
            proto::PayInfo pi;
            memcpy(&pi, r.payload, sizeof(pi));
            onPayInfo(pi, now);
            break;
        }
        default:
            break;
    }
}

void serviceLink(uint32_t now) {
    espnow::Packet p;
    bool heard = false;   // any frame from the interior's MAC: this is its channel
    while (espnow::receive(p)) {
        heard = true;
        slink::RxResult r;
        gLink.onFrame(p.data, p.len, now, r);
        if (r.replyLen) espnow::send(r.reply, r.replyLen);
        if (r.kind == slink::RxResult::SessionUp) {
            Serial.println("[link] session keys installed");
            gSessionUpMs = now;
            gAwaitConfirm = true;   // a rekey keeps gSessionConfirmed, so the UI does not flicker
            gLastRxMs = now;
            sendHeartbeat(now);   // interior answers with STATUS -> confirms HS3 arrived
        } else if (r.kind == slink::RxResult::Message) {
            onMessage(r, now);
        }
        mbedtls_platform_zeroize(r.payload, sizeof(r.payload));
    }

    if (gLink.established(now) && now - gLastRxMs > EXT_LINK_TIMEOUT_MS) {
        Serial.println("[link] interior silent, dropping session");
        gLink.reset();
        gSessionConfirmed = false;
        gAwaitConfirm = false;
    }
    if (gLink.established(now) && gAwaitConfirm && now - gSessionUpMs > SESSION_CONFIRM_MS) {
        Serial.println("[link] session not confirmed, re-handshaking");
        gLink.reset();
        gSessionConfirmed = false;
        gAwaitConfirm = false;
    }

    // Heard the interior while hunting (even a frame that failed, e.g. an answer
    // to an older handshake): stop hunting and keep retrying on this channel.
    if (heard && !gLink.established(now) && espnow::channel() != gHomeCh) {
        Serial.printf("[link] interior heard on channel %u, staying here\n", espnow::channel());
        gHomeCh = espnow::channel();
        gPrefs.putUChar("ch", gHomeCh);
        gTries = 0;
    }
    const uint32_t retry = gLink.established(now) ? HANDSHAKE_RETRY_MS : handshakeRetryMs();
    if (gLink.rekeyDue(now) && (!gHsSent || now - gLastHsMs >= retry)) {
        if (!gLink.established(now)) huntStep();
        uint8_t hs[slink::MAX_FRAME];
        const size_t n = gLink.startHandshake(hs, sizeof(hs), now);
        if (n) espnow::send(hs, n);
        gLastHsMs = now;
        gHsSent = true;
    }

    if (gLink.established(now) && now - gLastHbMs >= HEARTBEAT_INTERVAL_MS) sendHeartbeat(now);

    const uint32_t fails = gLink.takeAuthFailures();
    if (fails) Serial.printf("[link] %lu frame(s) failed authentication\n", (unsigned long)fails);
}

// ------------------------------------------------------------- card / PIN ---

void submitPin(uint32_t now) {
    proto::AuthRequest req = {};
    esp_fill_random(&gReqId, sizeof(gReqId));
    req.reqId = gReqId;
    req.uidLen = gUidLen;
    memcpy(req.uid, gUid, gUidLen);
    req.pinLen = gPinLen;
    memcpy(req.pin, gPin, gPinLen);
    wipeCredentials();
    if (linkUp(now)) {
        sendMsg(proto::AUTH_REQUEST, &req, sizeof(req), now);
        gVerifyStartMs = now;
        setUi(Ui::Verifying, now);
    } else {
        showResult("NO LINK TO LOCK", "OFFLINE", Tone::Fail, RESULT_FAIL_MS, now);
    }
    mbedtls_platform_zeroize(&req, sizeof(req));
}

// Card + 'A': ask the interior to lock. Only the card UID is sent.
void submitLock(uint32_t now) {
    proto::LockRequest req = {};
    esp_fill_random(&gReqId, sizeof(gReqId));
    req.reqId = gReqId;
    req.uidLen = gUidLen;
    memcpy(req.uid, gUid, gUidLen);
    wipeCredentials();
    if (linkUp(now)) {
        sendMsg(proto::LOCK_REQUEST, &req, sizeof(req), now);
        gVerifyStartMs = now;
        setUi(Ui::Verifying, now);
    } else {
        showResult("NO LINK TO LOCK", "OFFLINE", Tone::Fail, RESULT_FAIL_MS, now);
    }
    mbedtls_platform_zeroize(&req, sizeof(req));
}

void pollRfid(uint32_t now) {
    if (now - gLastRfidPollMs < RFID_POLL_MS) return;
    if (now - gOled.lastBusMs() < RC522_RESET_SETTLE_MS) return;   // RC522 just reset by SCL
    gLastRfidPollMs = now;

    if (gRfidNeedsInit || !gRfid.isConfigured()) {
        if (!gRfid.init()) {
            if (!gRfidWarned) Serial.println("[rfid] RC522 not responding");
            gRfidWarned = true;
            return;
        }
        if (gRfidWarned || gRfidNeedsInit) {
            Serial.printf("[rfid] RC522 ready, version 0x%02X\n", gRfid.version());
        }
        gRfidWarned = false;
        gRfidNeedsInit = false;
    }

    uint8_t uid[proto::UID_MAX];
    uint8_t len = 0;
    if (!gRfid.readUid(uid, len)) return;
    if ((int32_t)(now - gCardCooldownUntil) < 0) return;
    memcpy(gUid, uid, len);
    gUidLen = len;
    mbedtls_platform_zeroize(uid, sizeof(uid));
    Serial.printf("[rfid] card read, %u-byte UID\n", len);
    gKeyPressed = false;
    gPinLen = 0;
    gPinTooShort = false;
    gLastKeyMs = now;
    setUi(Ui::PinEntry, now);
}

void sendPay(uint8_t action, uint32_t now) {
    proto::PayStart q = {};
    esp_fill_random(&q.reqId, sizeof(q.reqId));
    q.action = action;
    sendMsg(proto::PAY_START, &q, sizeof(q), now);
}

void keypadIdleHook() {
    if (!gKeypad.active()) return;
    const char k = gKeypad.poll(millis());
    if (k && (uint8_t)(gKeyHead - gKeyTail) < sizeof(gKeyQueue)) gKeyQueue[gKeyHead++ % sizeof(gKeyQueue)] = k;
}

char nextKey(uint32_t now) {
    if (gKeyTail != gKeyHead) return gKeyQueue[gKeyTail++ % sizeof(gKeyQueue)];
    return gKeypad.poll(now);
}

void handleKeys(uint32_t now) {
    const char k = nextKey(now);
    if (k) {
        const bool firstKey = !gKeyPressed;
        gKeyPressed = true;
        gLastKeyMs = now;
        gLastActivityMs = now;
        gUiDirty = true;
        gPinTooShort = false;
        if (k >= '0' && k <= '9') Serial.printf("[key] digit (%u entered)\n", gPinLen < proto::PIN_MAX ? gPinLen + 1 : gPinLen);
        else Serial.printf("[key] %c\n", k);
        if (k >= '0' && k <= '9') {
            if (gPinLen < proto::PIN_MAX) gPin[gPinLen++] = k;
        } else if (k == KEY_CLEAR && STAR_FIRST_LOCKS && firstKey) {
            Serial.println("[ui] lock request (card + *)");
            submitLock(now);
            return;
        } else if (k == KEY_CLEAR) {
            if (gPinLen) {
                mbedtls_platform_zeroize(gPin, sizeof(gPin));
                gPinLen = 0;
            } else {
                wipeCredentials();
                setUi(Ui::CardWait, now);
                return;
            }
        } else if (k == KEY_LOCK) {
            Serial.println("[ui] lock request (card + A)");
            submitLock(now);
            return;
        } else if (k == KEY_SUBMIT) {
            if (gPinLen == 0 && (gStatus.flags & proto::STATUS_PHONE_PIN)) {
                Serial.println("[ui] using the PIN entered on the phone");
                submitPin(now);   // pinLen 0 = phone PIN
                return;
            }
            if (gPinLen >= proto::PIN_MIN) {
                submitPin(now);
                return;
            }
            gPinTooShort = true;
            Serial.printf("[ui] PIN too short (%u digits), not sent\n", gPinLen);
        }
    }
    if (now - gLastKeyMs > PIN_ENTRY_TIMEOUT_MS) {
        Serial.println("[ui] PIN entry timed out");
        wipeCredentials();
        setUi(Ui::CardWait, now);
    }
}

// Pay mode keys: '#' asks for the QR, '*' goes back.
void handlePayKeys(uint32_t now) {
    const char k = nextKey(now);
    if (!k) return;
    gLastActivityMs = now;
    if (!gOled.isOn()) {
        gUiDirty = true;   // first key only wakes the screen
        return;
    }
    Serial.printf("[key] %c\n", k >= '0' && k <= '9' ? 'd' : k);
    if (k == KEY_SUBMIT && (gUi == Ui::PayIdle || gUi == Ui::PayQr)) {
        Serial.println("[ui] pay: QR requested");
        sendPay(proto::PAY_ACT_START, now);
        gPayStartMs = now;
        if (gUi == Ui::PayIdle) setUi(Ui::PayWait, now);
    } else if (k == KEY_CLEAR && (gUi == Ui::PayWait || gUi == Ui::PayQr)) {
        Serial.println("[ui] pay: back");
        sendPay(proto::PAY_ACT_CANCEL, now);
        setUi(Ui::PayIdle, now);
    }
}

#ifdef ATDS_TEST_HOOKS
// TEST BUILD ONLY (env:exterior_test). "auth <uid hex> <pin>" over USB serial
// stands in for the RC522 and keypad so tools/link_test.py can drive the whole
// link without peripherals. Never ship a board with this build.

bool parseUid(const char* s, uint8_t* out, uint8_t& len) {
    const size_t n = strlen(s);
    if (n % 2 || n / 2 > proto::UID_MAX || n == 0) return false;
    for (size_t i = 0; i < n / 2; i++) {
        char b[3] = {s[2 * i], s[2 * i + 1], 0};
        char* end;
        out[i] = (uint8_t)strtoul(b, &end, 16);
        if (*end) return false;
    }
    len = (uint8_t)(n / 2);
    return true;
}

void testCommand(char* line, uint32_t now) {
    // "qr <fee> <url>": show a payment QR as if the interior sent it (scan tests).
    if (!strncmp(line, "qr ", 3)) {
        char* fee = strtok(line + 3, " ");
        char* url = strtok(nullptr, " ");
        char* secs = strtok(nullptr, " ");   // optional: how long the code stays up (default 120 s)
        if (!fee || !url || strlen(url) > proto::PAY_URL_MAX) {
            Serial.println("[test] usage: qr <fee NGN> <url up to 55 chars> [seconds]");
            return;
        }
        gPayAmount = (uint32_t)atoi(fee);
        strlcpy(gPayUrl, url, sizeof(gPayUrl));
        gPayUntil = now + (uint32_t)(secs ? constrain(atol(secs), 10L, 86400L) : 120L) * 1000;
        gPayTest = true;
        setUi(Ui::PayQr, now);
        int size = 0;
        const bool ok = gOled.qr(gPayUrl, gQrStyle, &size);
        const char* id = strrchr(gPayUrl, '/');
        Serial.printf("[test] qr %s %s %lus %dmod st%u\n", ok ? "shown" : "NOFIT", id ? id + 1 : gPayUrl,
                      (unsigned long)((gPayUntil - now) / 1000), size, gQrStyle);
        return;
    }
    if (!strncmp(line, "qrstyle ", 8) || !strncmp(line, "contrast ", 9)) {
        const bool st = line[0] == 'q';
        const int v = strtol(line + (st ? 8 : 9), nullptr, 0);
        if (st) gQrStyle = (uint8_t)(v & 3);
        else gQrContrast = (uint8_t)constrain(v, 0, 255);
        if (gUi == Ui::PayQr) {
            gOled.setContrast(gQrContrast);
            gUiDirty = true;
        }
        Serial.printf("[test] qr style %u (%s%s), contrast 0x%02X\n", gQrStyle, gQrStyle & 1 ? "inverted" : "normal",
                      gQrStyle & 2 ? ", compact" : "", gQrContrast);
        return;
    }
    if (!strcmp(line, "paid")) {   // as if the interior had confirmed a payment
        proto::PayInfo pi = {};
        pi.state = proto::PAY_PAID;
        pi.amountNgn = gPayAmount;
        onPayInfo(pi, now);
        Serial.println("[test] paid screen");
        return;
    }
    if (!strcmp(line, "qrdump")) {
        gOled.qrDump();
        return;
    }
    if (!strncmp(line, "key ", 4) && line[4]) {   // pay mode: simulated keypad key
        if ((uint8_t)(gKeyHead - gKeyTail) < sizeof(gKeyQueue)) gKeyQueue[gKeyHead++ % sizeof(gKeyQueue)] = line[4];
        Serial.printf("[test] key %c queued\n", line[4]);
        return;
    }
    char* cmd = strtok(line, " ");
    char* uid = strtok(nullptr, " ");
    char* pin = strtok(nullptr, " ");
    if (cmd && !strcmp(cmd, "lock") && uid) {
        uint8_t u[proto::UID_MAX];
        uint8_t uLen = 0;
        if (!parseUid(uid, u, uLen) || !linkUp(now) || !(gUi == Ui::CardWait || gUi == Ui::Lockout)) {
            Serial.println("[test] not ready");
            return;
        }
        memcpy(gUid, u, uLen);
        gUidLen = uLen;
        Serial.println("[test] lock sent");
        submitLock(now);
        return;
    }
    if (!cmd || strcmp(cmd, "auth") != 0 || !uid || !pin) {
        Serial.println("[test] usage: auth <uid hex> <pin digits> | lock <uid hex>");
        return;
    }
    const size_t pinLen = strlen(pin);
    bool digits = pinLen >= 1 && pinLen <= proto::PIN_MAX;   // short PINs allowed: interior must reject
    for (size_t i = 0; digits && i < pinLen; i++) digits = pin[i] >= '0' && pin[i] <= '9';
    uint8_t u[proto::UID_MAX];
    uint8_t uLen = 0;
    if (!digits || !parseUid(uid, u, uLen)) {
        Serial.println("[test] bad uid or pin");
        return;
    }
    // Lockout is allowed on purpose: the interior must refuse even if the exterior UI is bypassed.
    if (!linkUp(now) || !(gUi == Ui::CardWait || gUi == Ui::Lockout)) {
        Serial.println("[test] not ready");
        return;
    }
    memcpy(gUid, u, uLen);
    gUidLen = uLen;
    memcpy(gPin, pin, pinLen);
    gPinLen = (uint8_t)pinLen;
    mbedtls_platform_zeroize(u, sizeof(u));
    Serial.println("[test] auth sent");
    submitPin(now);
}

#endif

// USB serial console. Production: only "identify". Test build: also "auth".
void consoleCommand(char* line, uint32_t now) {
    if (!strncmp(line, "identify", 8) && (line[8] == 0 || line[8] == ' ')) {
        const int s = line[8] ? constrain(atoi(line + 9), 1, 300) : 30;
        gIdentifyUntil = now + (uint32_t)s * 1000;
        Serial.printf("[ext] EXTERIOR board: slow blink, red LED + onboard blue LED, for %d s\n", s);
        return;
    }
#ifdef ATDS_TEST_HOOKS
    testCommand(line, now);
#else
    Serial.println("[ext] commands: identify [seconds]");
#endif
}

void serviceConsole(uint32_t now) {
    while (Serial.available()) {
        const char c = (char)Serial.read();
        if (c == '\r' || c == '\n') {
            if (!gTestLen) continue;
            gTestLine[gTestLen] = 0;
            gTestLen = 0;
            consoleCommand(gTestLine, now);
        } else if (gTestLen < sizeof(gTestLine) - 1) {
            gTestLine[gTestLen++] = c;
        }
    }
}

}  // namespace

void setup() {
    setCpuFrequencyMhz(CPU_MHZ);
    Serial.begin(115200);
    delay(50);
    Serial.println("\n[ext] anti-theft exterior module, Rev B wiring");
#ifdef ATDS_TEST_HOOKS
    Serial.printf("[ext] TEST BUILD: serial auth hook on, rekey every %lu s. Do not ship.\n",
                  (unsigned long)(slink::REKEY_INTERVAL_MS / 1000));
#endif

    pinMode(PIN_LED_GREEN, OUTPUT);
    pinMode(PIN_LED_BLUE, OUTPUT);
    pinMode(PIN_LED_RED, OUTPUT);   // also the buzzer pin
    if (!BUZZER_ACTIVE) ledcSetup(BUZZER_LEDC_CH, 2000, 10);
    // Strongest pad drive (~40 mA class) for the buzzer, which shares the pin with the LED.
    gpio_set_drive_capability((gpio_num_t)PIN_BUZZER, GPIO_DRIVE_CAP_3);
    pinMode(PIN_ONBOARD_LED, OUTPUT);
    digitalWrite(PIN_ONBOARD_LED, LOW);
    digitalWrite(PIN_LED_BLUE, HIGH);

    gKeypad.end();   // all keypad pins high-impedance until the PIN phase
    gRfid.begin(PIN_RC522_CS, RC522_SPI_HZ);
    gOled.setColumnOffset(OLED_COL_OFFSET);
    gOled.setIdleHook(keypadIdleHook);
    if (!gOled.begin(PIN_I2C_SDA, PIN_I2C_SCL, OLED_ADDR, OLED_I2C_HZ, OLED_FLIP))
        Serial.println("[oled] SSD1306 not found at 0x3C");

    if (!espnow::begin(ATDS_MAC_EXTERIOR, ATDS_MAC_INTERIOR, ESPNOW_CHANNEL, WIFI_MAX_TX_QDBM)) {
        Serial.println("[ext] ESP-NOW init failed, restarting in 5 s");
        delay(5000);
        ESP.restart();
    }
    gPrefs.begin("atds_ext", false);
    gHomeCh = gPrefs.getUChar("ch", ESPNOW_CHANNEL);
    if (gHomeCh < 1 || gHomeCh > 13) gHomeCh = ESPNOW_CHANNEL;
    espnow::setChannel(gHomeCh);
    Serial.printf("[link] looking for the interior on channel %u first\n", gHomeCh);
    gLink.begin(slink::Role::Exterior, ATDS_PSK, ATDS_MAC_EXTERIOR, ATDS_MAC_INTERIOR, rng);
    setUi(Ui::Linking, millis());
}

void loop() {
    const uint32_t now = millis();
    serviceLink(now);
    serviceConsole(now);
    const bool up = linkUp(now);

    switch (gUi) {
        case Ui::Linking:
            if (up) setUi(homeUi(), now);
            break;
        case Ui::PayIdle:
        case Ui::PayWait:
        case Ui::PayQr:
        case Ui::PayDoor:
            if (!up && !gPayTest) {
                setUi(Ui::Linking, now);
                break;
            }
            handlePayKeys(now);
            if (gUi == Ui::PayWait && now - gPayStartMs > PAY_WAIT_TIMEOUT_MS) {
                sendPay(proto::PAY_ACT_CANCEL, now);
                showResult("NO ANSWER", "TRY AGAIN", Tone::Fail, PAY_MSG_MS, now);
            } else if (gUi == Ui::PayQr && (int32_t)(now - gPayUntil) >= 0) {
                gPayTest = false;
                sendPay(proto::PAY_ACT_CANCEL, now);
                showResult("CODE EXPIRED", "PRESS #", Tone::Info, PAY_MSG_MS, now);
            } else if (gUi == Ui::PayDoor) {
                const bool done = gPaidSawMove && gStatus.lock == proto::LOCK_LOCKED;
                if (done && !gPayUntil) gPayUntil = now | 1;   // show "LOCKED" briefly
                if ((done && now - gPayUntil > 2000) || now - gPayStartMs > PAY_DOOR_TIMEOUT_MS ||
                    gStatus.lock == proto::LOCK_FAULT) {
                    gPayUntil = 0;
                    if (gStatus.lock == proto::LOCK_FAULT) showResult("LOCK PROBLEM", "SORRY", Tone::Fail, PAY_MSG_MS, now);
                    else setUi(Ui::PayIdle, now);
                }
            } else if (gUi == Ui::PayIdle && gOled.isOn() && now - gLastActivityMs > OLED_SLEEP_MS * 10) {
                gOled.power(false);   // 5 minutes idle: screen off (any key wakes it)
            }
            break;
        case Ui::CardWait:
            if (payMode()) {
                setUi(Ui::PayIdle, now);
                break;
            }
            if (!up) {
                setUi(Ui::Linking, now);
                break;
            }
            pollRfid(now);
            if (gOled.isOn() && now - gLastActivityMs > OLED_SLEEP_MS) gOled.power(false);
            break;
        case Ui::PinEntry:
            handleKeys(now);
            break;
        case Ui::Verifying:
            if (now - gVerifyStartMs > VERIFY_TIMEOUT_MS) {
                Serial.println("[auth] result TIMEOUT attempts_left=0 lockout=0s");
                showResult("NO RESPONSE", "TIMEOUT", Tone::Fail, RESULT_FAIL_MS, now);
            }
            break;
        case Ui::Result:
            if ((int32_t)(now - gResultUntil) >= 0) setUi(up ? homeUi() : Ui::Linking, now);
            break;
        case Ui::Lockout:
            if ((int32_t)(now - gLockoutUntil) >= 0) setUi(up ? homeUi() : Ui::Linking, now);
            break;
    }

    // While asleep in CardWait, only wake the display for a state change.
    // Someone is shaking the door: buzzer on and the screen flashing, for as
    // long as the interior reports it (it stops 5 s after the last knock).
    static bool shook = false, inv = false;
    static uint32_t lastFlash = 0;
    const bool shaking = gStatus.flags & proto::STATUS_SHAKING;
    if (shaking) {
        if (!shook) {
            Serial.println("[alarm] door being shaken: buzzer + flashing screen");
            if (!gOled.isOn()) gOled.power(true);
            gUiDirty = true;
        }
        if (!gPatLoop) play(BEEP_TAMPER, true);
        gTamperUntil = now + 600;   // keeps the loop going while the flag is on
        if (now - lastFlash >= 90) {
            inv = !inv;
            gOled.invert(inv);
            lastFlash = now;
        }
    } else if (shook) {
        Serial.println("[alarm] shaking stopped");
        gOled.invert(false);
        inv = false;
    }
    shook = shaking;
    if ((gUi != Ui::CardWait && gUi != Ui::PayIdle) || gOled.isOn() || gUiDirty) render(now);
    serviceBuzzer(now);
    updateLeds(now);

    // OLED self-repair (glitches on the bench wiring).
    static uint32_t lastRepairMs = 0, lastErrors = 0;
    if (gOled.present() && gOled.isOn()) {
        const uint32_t errs = gOled.writeErrors();
        // Timed repairs are skipped on the tap-card screen: each one is I2C traffic
        // on GPIO22, which resets the card reader. A failed write still repairs.
        const bool timed = gUi != Ui::CardWait && now - lastRepairMs >= OLED_REPAIR_MS;
        if (errs != lastErrors || timed) {
            if (errs != lastErrors)
                Serial.printf("[oled] %lu failed I2C write(s), repairing display\n", (unsigned long)(errs - lastErrors));
            lastErrors = errs;
            lastRepairMs = now;
            gOled.repair();
            lastErrors = gOled.writeErrors();
        }
    }
    delay(1);
}
