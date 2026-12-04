// Exterior module (keypad, RC522, OLED, LEDs). Hardware Rev B, wiring unchanged.
// Defaults that still need team confirmation are marked TBC (docs/OPEN_QUESTIONS.md).
#pragma once
#include <stdint.h>

// ---- Keypad (SW1) ---------------------------------------------------------
// C4 (GPIO23) is shared with RC522 MOSI: the keypad is only scanned while SPI
// is stopped (PIN phase). See docs/DESIGN.md section 3.1.
constexpr uint8_t PIN_KP_ROWS[4] = {13, 14, 27, 26};   // R1..R4
constexpr uint8_t PIN_KP_COLS[4] = {25, 33, 32, 23};   // C1..C4
// TBC (Q4): C4 assumed to be the A/B/C/D column.
constexpr char KEYMAP[4][4] = {
    {'1', '2', '3', 'A'},
    {'4', '5', '6', 'B'},
    {'7', '8', '9', 'C'},
    {'*', '0', '#', 'D'},
};
constexpr char KEY_CLEAR = '*';
constexpr char KEY_SUBMIT = '#';
constexpr char KEY_LOCK = 'A';   // card + A: lock the door (no PIN), if the keypad's A works
// Card + '*' as the FIRST key after the card read also locks. Once any key has
// been pressed, '*' only clears the digits / cancels, as before.
constexpr bool STAR_FIRST_LOCKS = true;
constexpr uint32_t KEYPAD_SCAN_MS = 5;
constexpr uint8_t KEYPAD_DEBOUNCE_SCANS = 3;

// ---- RC522 (MOD2) ---------------------------------------------------------
constexpr uint8_t PIN_SPI_SCK = 18;
constexpr uint8_t PIN_SPI_MISO = 19;
constexpr uint8_t PIN_SPI_MOSI = 23;   // shared with keypad C4
constexpr uint8_t PIN_RC522_CS = 5;
// RC522 RST is wired to GPIO22 (OLED SCL). The firmware never drives it as RST.
constexpr uint32_t RC522_SPI_HZ = 4000000;
constexpr uint32_t RFID_POLL_MS = 200;
// Every I2C transfer pulses RST low (hard power-down). Wait this long after the
// last I2C activity before talking to the RC522 again.
constexpr uint32_t RC522_RESET_SETTLE_MS = 50;
// Ignore cards for this long after returning to the "tap card" screen.
constexpr uint32_t CARD_COOLDOWN_MS = 1500;

// ---- OLED (SSD1306 128x32, I2C) -------------------------------------------
constexpr uint8_t PIN_I2C_SDA = 21;
constexpr uint8_t PIN_I2C_SCL = 22;   // shared with RC522 RST
constexpr uint8_t OLED_ADDR = 0x3C;
constexpr uint32_t OLED_I2C_HZ = 100000;   // 400 kHz failed on the bench wiring
constexpr bool OLED_FLIP = false;     // rotate 180 degrees
// Panel height: 32 for the 0.91" 128x32, 64 for the 0.96" 128x64 (same wires).
// A 64-row panel driven as 32 rows shows everything squashed into one half.
// Screens are laid out for 32 rows and centred on a 64-row panel; the payment
// QR uses the full height there (2 pixels per module).
constexpr int OLED_ROWS = 64;
constexpr uint8_t OLED_COL_OFFSET = 0;   // 0 = SSD1306, 2 = SH1106 (find out with kick test 'oled')
constexpr uint32_t OLED_SLEEP_MS = 30000;
// ---- Pay mode (docs/PAY_MODE.md) -------------------------------------------
// The payment QR fills the screen on its own (no text) at 1 pixel per module:
// about 5 mm on the 0.91" panel. Hold the phone 10-15 cm away and zoom in 2-3x
// rather than close up (phones can't focus closer). Fee: on the screens before.
// Style: bit 0 inverted (lit modules on the dark panel), bit 1 compact link
// (25 x 25 instead of 29 x 29, bigger border). Test build: "qrstyle n".
constexpr uint8_t PAY_QR_STYLE = 2;
constexpr uint8_t PAY_QR_CONTRAST = 0x20;        // dimmer than normal (0x8F): less glow between modules
constexpr uint32_t PAY_WAIT_TIMEOUT_MS = 20000;  // no QR from the interior by then: give up
constexpr uint32_t PAY_DOOR_TIMEOUT_MS = 90000;  // paid-entry screen ends by itself after this
constexpr uint32_t PAY_MSG_MS = 3000;
// Self-repair: resend the OLED setup and the full frame this often, and at once
// after a failed I2C write. Each repair resets the RC522 (shared GPIO22), which
// the card poll already handles.
constexpr uint32_t OLED_REPAIR_MS = 5000;

// ---- LEDs (active high) ---------------------------------------------------
constexpr uint8_t PIN_LED_GREEN = 4;
// Green D4 = accepted, blue TX2 = waiting for a card / in use, red RX2 = denied.
constexpr uint8_t PIN_LED_BLUE = 17;     // TX2 (was the yellow LED)
constexpr uint8_t PIN_LED_RED = 16;

// ---- Buzzer (bench addition, on the same GPIO16 as the red LED) -----------
// Buzzer + to GPIO16 (bridged with the red LED's resistor), buzzer - to GND.
// Because the pin is shared, the red LED glows while a tone plays.
constexpr uint8_t PIN_BUZZER = 16;
constexpr uint8_t BUZZER_LEDC_CH = 0;   // exterior uses no other LEDC channel
// TBC (Q24): passive buzzer (needs a tone) or active buzzer (beeps on any HIGH).
// With an ACTIVE buzzer, every steady red LED would also sound, so the red LED
// then only lights while the buzzer pattern plays.
constexpr bool BUZZER_ACTIVE = false;
constexpr bool BUZZER_ENABLED = true;
constexpr uint32_t TAMPER_BEEP_MS = 30000;
// A passive piezo is loudest at its resonant frequency (often 2-4 kHz).
// Find it with the kick test 'sweep' and put the loudest value here (Q24).
constexpr uint16_t BUZZER_HZ = 2700;       // main tone: granted, tamper
constexpr uint16_t BUZZER_LOW_HZ = 1800;
// GRANTED plays half the Jingle Bells chorus (about 6.5 s, carries on after the
// screen returns to "tap card"). false = the two short chirps.
constexpr bool WELCOME_TUNE = true;
constexpr uint16_t TUNE_EIGHTH_MS = 100;   // tempo: 100 ms per eighth note = 150 BPM
constexpr bool TUNE_OCTAVE_UP = false;     // true = one octave higher (louder, thinner)   // "low" tone: denied, lockout, tamper alternate   // tamper pattern length after an alarm starts

// ---- UI timing ------------------------------------------------------------
constexpr uint32_t PIN_ENTRY_TIMEOUT_MS = 15000;
constexpr uint32_t VERIFY_TIMEOUT_MS = 3000;
constexpr uint32_t RESULT_OK_MS = 3000;
constexpr uint32_t RESULT_FAIL_MS = 2000;

// ---- Link -----------------------------------------------------------------
constexpr uint32_t HANDSHAKE_RETRY_MS = 3000;
// The interior moves to the home router's channel when it joins the home WiFi.
// With no session, the exterior tries its last good channel a few times, then
// one handshake per channel 1..13 (HUNT_STEP_MS each) until the interior answers.
constexpr uint32_t HUNT_STEP_MS = 1200;   // long enough for a busy interior to answer
constexpr uint8_t HUNT_HOME_TRIES = 3;
// Session counts as confirmed only after the first STATUS from the interior.
constexpr uint32_t SESSION_CONFIRM_MS = 3000;

// ---- Power (AMS1117 heat mitigation, Q9) ----------------------------------
constexpr uint32_t CPU_MHZ = 80;
// Max WiFi TX power in 0.25 dBm units (34 = 8.5 dBm). 0 = SDK default.
constexpr int8_t WIFI_MAX_TX_QDBM = 34;
