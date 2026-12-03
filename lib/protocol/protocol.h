// Application messages carried inside the secure link (docs/DESIGN.md 4.4).
// All multi-byte fields are little endian (both ends are ESP32).
// Every type has one fixed payload size, so frame length leaks nothing
// (for example PIN length).
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace proto {

enum MsgType : uint8_t {
    AUTH_REQUEST = 0x20,   // exterior -> interior
    AUTH_RESULT = 0x21,    // interior -> exterior
    LOCK_REQUEST = 0x22,   // exterior -> interior: card + 'A' (no PIN)
    PAY_START = 0x23,      // exterior -> interior: pay mode, '#' pressed (or '*' to cancel)
    HEARTBEAT = 0x30,      // exterior -> interior
    STATUS = 0x31,         // interior -> exterior
    PAY_INFO = 0x32,       // interior -> exterior: payment QR and progress (pay mode)
};

constexpr size_t UID_MAX = 10;
constexpr size_t PIN_MIN = 4;
constexpr size_t PIN_MAX = 8;

enum AuthCode : uint8_t {
    AUTH_GRANTED = 1,
    AUTH_DENIED = 2,
    AUTH_LOCKED_OUT = 3,
    AUTH_FAULT = 4,
    AUTH_BUSY = 5,
    AUTH_ENROLL_AGAIN = 6,   // enroll step 1 stored: tap the same card, same PIN again
    AUTH_ENROLL_OK = 7,
    AUTH_ENROLL_FAIL = 8,
    AUTH_LOCKING = 9,        // lock request accepted, bolt being thrown (or already locked)
    AUTH_LOCK_REFUSED = 10,  // attemptsLeft carries a LockRefusal reason
    AUTH_PIN_SET = 11,       // shared PIN changed
    AUTH_PAY_MODE = 12,      // the door is in pay mode: cards do nothing, pay to enter
};

enum LockRefusal : uint8_t {
    REFUSE_DOOR_OPEN = 1,
    REFUSE_BUSY = 2,         // a move is in progress
    REFUSE_FAULT = 3,
};

enum LockState : uint8_t {
    LOCK_UNKNOWN = 0,
    LOCK_LOCKED = 1,
    LOCK_UNLOCKING = 2,
    LOCK_UNLOCKED = 3,
    LOCK_LOCKING = 4,
    LOCK_FAULT = 5,
    LOCK_HOLDING = 6,     // latch held open: push the door
    LOCK_RELEASING = 7,   // latch being released after the door opened
};

enum AlarmCause : uint8_t {
    ALARM_NONE = 0,
    ALARM_FORCED_DOOR = 1,   // door opened while bolt locked
    ALARM_INTRUSION = 2,     // SW-420 vibration (GPIO32)
    ALARM_TAMPER_LINK = 3,   // exterior silent while armed
    ALARM_TAMPER_RF = 4,     // repeated authentication failures on the radio link
    ALARM_BOLT_TAMPER = 5,   // bolt left "locked" without a command
    ALARM_MOTION = 6,        // HC-SR501 PIR (GPIO34)
};

enum StatusFlags : uint8_t {
    STATUS_ARMED = 0x01,
    STATUS_DISARMED = 0x02,   // alarms suppressed (serial "disarm")
    STATUS_ENROLL = 0x04,
    STATUS_DOOR_OPEN = 0x08,
    STATUS_PHONE_PIN = 0x10,   // a dashboard PIN is waiting: card + '#' with no digits uses it
    STATUS_PAY_MODE = 0x20,    // pay mode: entry by payment (Zend), no cards
    STATUS_SHAKING = 0x40,     // vibration alarm and the door is still being shaken: siren + screen flashing
};

// Pay mode (docs/PAY_MODE.md).
enum PayAction : uint8_t { PAY_ACT_START = 1, PAY_ACT_CANCEL = 2 };
enum PayState : uint8_t {
    PAY_IDLE = 0,      // fee only, for the idle screen
    PAY_GETTING = 1,   // asking Zend for a payment request
    PAY_SHOW = 2,      // url + secsLeft: show the QR
    PAY_PAID = 3,      // verified payment: the door is opening
    PAY_EXPIRED = 4,   // QR time is up
    PAY_OFFLINE = 5,   // no home WiFi or Zend not reachable
    PAY_ERROR = 6,     // Zend refused the request
    PAY_BUSY = 7,      // the door is not locked and idle yet
    PAY_ALARM = 8,     // an alarm is on: no paid entry until it is cleared
};
constexpr size_t PAY_URL_MAX = 55;   // QR version 3 (29 x 29) holds 53 bytes; the interior checks
struct __attribute__((packed)) PayStart {
    uint32_t reqId;
    uint8_t action;      // PayAction
    uint8_t reserved[3];
};
struct __attribute__((packed)) PayInfo {
    uint8_t state;       // PayState
    uint8_t urlLen;
    uint16_t secsLeft;   // PAY_SHOW: seconds the QR stays valid
    uint32_t amountNgn;  // the fee
    char url[56];        // PAY_SHOW only, not terminated, zero padded
};
struct __attribute__((packed)) AuthRequest {
    uint32_t reqId;
    uint8_t uidLen;
    uint8_t uid[UID_MAX];   // zero padded
    uint8_t pinLen;
    char pin[PIN_MAX];      // ASCII digits, zero padded, not terminated
};

struct __attribute__((packed)) LockRequest {
    uint32_t reqId;
    uint8_t uidLen;
    uint8_t uid[UID_MAX];   // zero padded
    uint8_t reserved[9];    // zero; same size as AuthRequest
};

struct __attribute__((packed)) AuthResult {
    uint32_t reqId;
    uint8_t code;           // AuthCode
    uint8_t attemptsLeft;   // before lockout
    uint16_t lockoutS;      // remaining lockout seconds when code == AUTH_LOCKED_OUT
};

struct __attribute__((packed)) Heartbeat {
    uint32_t uptimeS;
    uint8_t extState;
    uint8_t reserved[3];
};

struct __attribute__((packed)) Status {
    uint8_t lock;    // LockState
    uint8_t alarm;   // AlarmCause
    uint8_t flags;   // StatusFlags
    uint8_t reserved;
};

static_assert(sizeof(AuthRequest) == 24, "AuthRequest layout");
static_assert(sizeof(AuthResult) == 8, "AuthResult layout");
static_assert(sizeof(LockRequest) == 24, "LockRequest layout");
static_assert(sizeof(Heartbeat) == 8, "Heartbeat layout");
static_assert(sizeof(Status) == 4, "Status layout");
static_assert(sizeof(PayStart) == 8, "PayStart layout");
static_assert(sizeof(PayInfo) == 64, "PayInfo layout (secure link MAX_PAYLOAD)");

// Exact payload size for a type, 0 for unknown types.
inline size_t payloadSize(uint8_t type) {
    switch (type) {
        case AUTH_REQUEST: return sizeof(AuthRequest);
        case AUTH_RESULT: return sizeof(AuthResult);
        case LOCK_REQUEST: return sizeof(LockRequest);
        case HEARTBEAT: return sizeof(Heartbeat);
        case STATUS: return sizeof(Status);
        case PAY_START: return sizeof(PayStart);
        case PAY_INFO: return sizeof(PayInfo);
        default: return 0;
    }
}

}  // namespace proto
