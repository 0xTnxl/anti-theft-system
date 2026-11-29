// The door on Zend (lib/Zend, from zendfi/zend-devices). Needs the home WiFi
// (homenet.h) and the device key + signing secret from `zend device pair`.
//
//   alerts    alarms, lockouts, faults and failed updates are pushed to the
//             owner's phone (max 8 an hour, the same kind at most every 10 min)
//   commands  from the owner's Zend app (Settings > Devices > Send a command):
//               lock     locks the door (same rules as the dashboard)
//               status   answers with a short sentence about the door
//             There is no unlock command, and there will not be one.
//             A command signed more than 2 minutes ago is refused.
//   anchor    the event log's newest chain tag is sent as a signed reading
//             ("log_head") every hour and shortly after important events.
//   pay mode  payment requests for the QR on the keypad screen, and the
//             signed "paid" events that open the door (docs/PAY_MODE.md).
//   bot       optional Zend bot (zbot_live_ key, scopes read,dm_send only):
//             a chat message to up to 3 @handles for every entry, paid or
//             card, and for every alert. No rate limit worth worrying about
//             (60 a minute), unlike device alerts (10 an hour).
//
// Zend calls block (TLS + long poll), so they run in their own task. Door
// actions are taken under web::lock(), like the dashboard's.
#pragma once
#include <Arduino.h>

namespace zendlink {

void begin();                 // after homenet::begin()
bool paired();
bool online();                // last call to Zend succeeded
void printStatus();
void statusJson(String& out); // fragment: "zend":{...}
// Console: zend key <zdevice_...> | zend secret <zdsig_...> | zend off | zend test
bool setKey(const char* key);
bool setSecret(const char* secret);
void forget();
void testAlert();
// Called by evlog after every record (door thread, lock held): never blocks.
void onEvent(uint8_t event, uint8_t slot, uint8_t detail, uint32_t arg1);

// Pay mode, door thread (lock held), never blocks. The answer comes back
// through app::payShow / app::payFail, called from the Zend task.
void payWanted(uint32_t feeNgn);
void payCancel();

// Alerts raised by the door thread itself (not from a log event).
enum AlertKind : uint8_t { K_TEST, K_ALARM, K_LOCKOUT, K_FAULT, K_UPDATE, K_LOG, K_WIPE, K_PAY, K_OPEN, K_COUNT };
void alert(AlertKind k, const char* text);

// Bot: zend bot <zbot_live_...> | zend notify @a,@b | zend tz <minutes from UTC>
bool setBotKey(const char* key);          // "" removes it
bool setNotify(const char* handles);      // comma separated, up to 3, "" = nobody
bool setTz(int minutes);                  // -720..840, default +60 (WAT)

}  // namespace zendlink
