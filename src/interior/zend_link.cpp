#include "zend_link.h"

#include <Preferences.h>
#include <WiFiClientSecure.h>
#include <Zend.h>
#include <ZendHttp.h>
#include <time.h>

#include "evlog.h"
#include "homenet.h"
#include "protocol.h"
#include "web.h"

namespace zendlink {
namespace {

constexpr uint32_t STACK = 16384;
constexpr int POLL_WAIT_S = 8;          // long poll; queued work waits at most this long
constexpr int POLL_WAIT_PAY_S = 2;      // pay mode: a '#' press is answered quickly
constexpr uint32_t ANCHOR_EVERY_MS = 3600000UL;
constexpr uint32_t ANCHOR_SOON_MS = 60000;
constexpr uint32_t COMMAND_MAX_AGE_S = 120;
constexpr uint8_t ALERTS_PER_HOUR = 8;  // Zend allows 10
constexpr uint32_t SAME_ALERT_GAP_MS = 600000;
constexpr uint32_t MIN_HEAP = 70000;    // a TLS session needs ~40 KB
// Pay mode: a request lives 150 s on Zend, the screen shows it for at most
// 120 s, and its payment is honoured until 60 s after Zend's expiry (events
// can arrive a little late). A QR is made per visitor, never in advance, so a
// photographed QR stops working soon after.
constexpr uint32_t PAY_REQ_SECS = 150;
constexpr uint32_t PAY_SHOW_MAX_S = 120;
constexpr uint32_t PAY_REUSE_MIN_S = 45;   // reuse the open request if it has this long left
constexpr uint32_t PAY_GRACE_MS = 60000;
constexpr const char* API_HOST = "api.usezend.app";

Preferences gPrefs;
char gKey[96] = "", gSecret[96] = "";
Zend* gZend = nullptr;
SemaphoreHandle_t gMx = nullptr;   // guards the shared fields (door thread <-> Zend task)
struct Alert {
    uint8_t kind;
    char text[140];                // Zend's device alert limit
};
Alert gQueue[4];
uint8_t gQueued = 0;
uint32_t gSentAt[ALERTS_PER_HOUR] = {};
uint8_t gSentIdx = 0;
uint32_t gKindAt[K_COUNT] = {};
bool gKindSeen[K_COUNT] = {};
uint32_t gAnchorDue = 0;
uint32_t gAnchoredSeq = 0;
volatile bool gOnline = false;
volatile uint32_t gLastOkMs = 0;
volatile bool gReload = false;

// ---- pay mode (guarded by gMx) ----
struct Pay {
    bool want = false, cancel = false;
    uint32_t wantFee = 0;
    bool active = false, paid = false;   // the request below
    char id[24] = "";
    char ref[40] = "";
    char url[64] = "";
    uint32_t fee = 0;
    uint32_t madeMs = 0;
    uint32_t counter = 0;
} gPay;

// ---- bot (guarded by gMx) ----
constexpr uint8_t MAX_NOTIFY = 3;
char gBotKey[100] = "";
char gNotify[MAX_NOTIFY][21] = {};
char gRoom[MAX_NOTIFY][48] = {};
int gTzMin = 60;
volatile bool gBotBad = false;   // Zend refused the bot key (expired after 90 days?)
struct BotMsg {
    char text[200];
    char cid[32];                // client_id: Zend never sends the same one twice
};
BotMsg gBotQ[6];
uint8_t gBotQueued = 0;
uint32_t gBotMsgNo = 0;

// Entry follow-up: a paid entry where nobody went in is reported.
bool gLastEntryPaid = false;
uint32_t gLastEntryKobo = 0;
char gLastEntryAt[12] = "";

struct Mx {
    Mx() { xSemaphoreTake(gMx, portMAX_DELAY); }
    ~Mx() { xSemaphoreGive(gMx); }
};

bool rateOk(uint32_t now);

const char* alarmText(uint8_t cause) {
    switch (cause) {
        case proto::ALARM_FORCED_DOOR: return "Your door was opened while it was locked.";
        case proto::ALARM_INTRUSION: return "Strong shaking or knocking was felt at your door.";
        case proto::ALARM_TAMPER_LINK: return "The keypad outside stopped answering while the door was armed.";
        case proto::ALARM_TAMPER_RF: return "Someone may be interfering with the door's radio.";
        case proto::ALARM_BOLT_TAMPER: return "The bolt moved without anyone using a card.";
        case proto::ALARM_MOTION: return "Movement was seen inside while the door was armed.";
        default: return "The door alarm went off.";
    }
}

// "14:02" in the owner's time zone, or "" before SNTP time.
void wallClock(char* out, size_t cap) {
    out[0] = 0;
    const uint32_t t = homenet::unixNow();
    if (!t) return;
    const time_t local = (time_t)t + gTzMin * 60;
    struct tm tm;
    gmtime_r(&local, &tm);
    snprintf(out, cap, "%02d:%02d", tm.tm_hour, tm.tm_min);
}

// "₦1,500"
void naira(uint32_t kobo, char* out, size_t cap) {
    const uint32_t n = kobo / 100;
    if (n >= 1000) snprintf(out, cap, "\u20A6%lu,%03lu", (unsigned long)(n / 1000), (unsigned long)(n % 1000));
    else snprintf(out, cap, "\u20A6%lu", (unsigned long)n);
}

// Door thread or Zend task: queue a chat message for the bot. Never blocks long.
void queueBot(const char* text) {
    Mx m;
    if (!gBotKey[0] || gBotBad || !gNotify[0][0] || gBotQueued >= sizeof(gBotQ) / sizeof(gBotQ[0])) return;
    BotMsg& b = gBotQ[gBotQueued++];
    strlcpy(b.text, text, sizeof(b.text));
    snprintf(b.cid, sizeof(b.cid), "atds-%lu-%lu", (unsigned long)evlog::bootCount(), (unsigned long)++gBotMsgNo);
}

// Device alert (rate limited by Zend) plus the same text by bot.
void queueAlert(AlertKind k, const char* text) {
    queueBot(text);
    Mx m;
    const uint32_t now = millis();
    if (gKindSeen[k] && now - gKindAt[k] < SAME_ALERT_GAP_MS) return;
    if (gQueued >= sizeof(gQueue) / sizeof(gQueue[0])) return;
    gKindSeen[k] = true;
    gKindAt[k] = now;
    gQueue[gQueued].kind = k;
    strlcpy(gQueue[gQueued].text, text, sizeof(gQueue[gQueued].text));
    gQueued++;
}

bool rateOk(uint32_t now) {
    const uint32_t oldest = gSentAt[gSentIdx];
    return !oldest || now - oldest >= 3600000UL;
}

void loadCreds() {
    gPrefs.getString("key", gKey, sizeof(gKey));
    gPrefs.getString("secret", gSecret, sizeof(gSecret));
    delete gZend;
    gZend = nullptr;
    if (gKey[0] && gSecret[0]) {
        gZend = new Zend(gKey, gSecret);
        gZend->setCursor(gPrefs.getLong("after", -1));
    }
    Mx m;
    gPrefs.getString("bot", gBotKey, sizeof(gBotKey));
    gTzMin = gPrefs.getInt("tz", 60);
    char list[80] = "";
    gPrefs.getString("notify", list, sizeof(list));
    memset(gNotify, 0, sizeof(gNotify));
    memset(gRoom, 0, sizeof(gRoom));
    uint8_t n = 0;
    for (char* tok = strtok(list, ","); tok && n < MAX_NOTIFY; tok = strtok(nullptr, ",")) {
        while (*tok == ' ' || *tok == '@') tok++;
        if (*tok) strlcpy(gNotify[n++], tok, sizeof(gNotify[0]));
    }
    gBotBad = false;
}

void sendAlerts() {
    for (;;) {
        Alert a;
        {
            Mx m;
            if (!gQueued || !rateOk(millis())) return;
            a = gQueue[0];
            memmove(gQueue, gQueue + 1, (gQueued - 1) * sizeof(Alert));
            gQueued--;
        }
        const bool ok = gZend->alert(a.text);
        Serial.printf("[zend] alert %s: %s\n", ok ? "sent" : "FAILED", a.text);
        if (!ok) return;
        {
            Mx m;
            gSentAt[gSentIdx] = millis() | 1;
            gSentIdx = (gSentIdx + 1) % ALERTS_PER_HOUR;
        }
        web::lock();
        evlog::append(evlog::EV_ZEND_ALERT, evlog::NO_SLOT, a.kind);
        web::unlock();
    }
}

// One call to the bot API. Returns the HTTP status; *code gets Zend's error code.
int botCall(const char* method, const String& path, const String& body, String& out, String* code) {
    char key[sizeof(gBotKey)];
    {
        Mx m;
        strlcpy(key, gBotKey, sizeof(key));
    }
    WiFiClientSecure tls;
    tls.setCACert(gZend->rootCA());
    const int st = zend::httpRequest(tls, API_HOST, method, path, key, body, out, 15000, 4096);
    if (code && st != 200 && st != 201) {
        JsonDocument d;
        *code = deserializeJson(d, out) ? String(st) : String(d["error"] | String(st).c_str());
    }
    return st;
}

// Sends the oldest queued message to every @handle. False to retry later.
bool sendBotOne() {
    BotMsg b;
    {
        Mx m;
        if (!gBotQueued) return false;
        b = gBotQ[0];
    }
    bool retry = false;
    for (uint8_t i = 0; i < MAX_NOTIFY; i++) {
        char handle[21], room[48];
        {
            Mx m;
            strlcpy(handle, gNotify[i], sizeof(handle));
            strlcpy(room, gRoom[i], sizeof(room));
        }
        if (!handle[0]) continue;
        String out, code;
        if (!room[0]) {
            const int st = botCall("POST", String("/api/v1/bot/dm/with/") + handle, "{}", out, &code);
            JsonDocument d;
            if ((st == 200 || st == 201) && !deserializeJson(d, out) && d["room_id"].is<const char*>()) {
                strlcpy(room, d["room_id"], sizeof(room));
                Mx m;
                strlcpy(gRoom[i], room, sizeof(room));
            } else {
                if (code == "FIRST_CONTACT_OFF")
                    Serial.printf("[bot] @%s must send the bot a message once before it can write to them\n", handle);
                else Serial.printf("[bot] can't open a chat with @%s (%s)\n", handle, code.c_str());
                if (code == "INVALID_API_KEY" || code == "BOT_SUSPENDED") gBotBad = true;
                retry |= st <= 0 || code == "RATE_LIMITED";
                continue;
            }
        }
        JsonDocument q;
        q["content"] = b.text;
        q["client_id"] = String(b.cid) + "-" + i;
        String body;
        serializeJson(q, body);
        const int st = botCall("POST", String("/api/v1/bot/dm/") + room + "/messages", body, out, &code);
        if (st == 200 || st == 201) continue;
        Serial.printf("[bot] message to @%s failed (%s)\n", handle, code.c_str());
        if (code == "INVALID_API_KEY" || code == "BOT_SUSPENDED") gBotBad = true;
        retry |= st <= 0 || code == "RATE_LIMITED";
    }
    if (retry && !gBotBad) return false;   // same client_id next time: no doubles
    Mx m;
    memmove(gBotQ, gBotQ + 1, (gBotQueued - 1) * sizeof(BotMsg));
    gBotQueued--;
    return true;
}

void anchor() {
    uint32_t seq;
    uint8_t tag[16];
    web::lock();
    seq = evlog::headSeq();
    evlog::headTag(tag);
    web::unlock();
    if (seq == gAnchoredSeq) return;
    char hex[33];
    for (int i = 0; i < 16; i++) snprintf(hex + 2 * i, 3, "%02x", tag[i]);
    const String ref = String(seq) + "-" + hex;   // tools/verify_log.py --anchor
    if (!gZend->reading("log_head", (float)seq, "", ref)) {
        Serial.printf("[zend] log anchor failed (%d)\n", gZend->lastStatus());
        return;
    }
    web::lock();
    evlog::append(evlog::EV_ZEND_ANCHOR, evlog::NO_SLOT, 0, seq);
    gAnchoredSeq = evlog::headSeq();
    web::unlock();
    Serial.printf("[zend] log anchored at seq %lu\n", (unsigned long)seq);
}

void ack(const ZendEvent& e, bool ok, const String& msg, evlog::ZendCommand c) {
    gZend->ack(e.commandId, ok, msg);
    web::lock();
    evlog::append(evlog::EV_ZEND_COMMAND, evlog::NO_SLOT, c, ok ? 1 : 0, (uint32_t)e.seq);
    web::unlock();
    Serial.printf("[zend] command %s: %s (%s)\n", e.data["name"].as<const char*>(), ok ? "done" : "refused",
                  msg.c_str());
}

void command(const ZendEvent& e) {
    const String name = e.data["name"] | "";
    const uint32_t now = homenet::unixNow();
    if (now && e.signedAt && (long)now - e.signedAt > (long)COMMAND_MAX_AGE_S) {
        ack(e, false, "That request is too old, please send it again.", evlog::ZC_STALE);
        return;
    }
    String msg;
    if (name == "lock") {
        web::lock();
        const bool ok = app::lock(msg);
        web::unlock();
        ack(e, ok, ok ? "Locking your door now." : "I couldn't lock it: " + msg, evlog::ZC_LOCK);
    } else if (name == "status") {
        web::lock();
        app::summary(msg);
        web::unlock();
        ack(e, true, msg, evlog::ZC_STATUS);
    } else {
        // Switching to pay mode remotely is refused on purpose: a stolen Zend
        // login could otherwise turn a home door into one that opens for money.
        ack(e, false, "This door understands: lock, status. It never unlocks remotely.", evlog::ZC_UNKNOWN);
    }
}

// ---------------------------------------------------------------- pay ---

void payShowLocked(const char* url, uint32_t secs) {
    web::lock();
    app::payShow(url, (uint16_t)secs);
    web::unlock();
}

void payFailLocked(uint8_t state) {
    web::lock();
    app::payFail(state);
    web::unlock();
}

void payService() {
    bool want, cancel;
    uint32_t fee;
    const uint32_t now = millis();
    {
        Mx m;
        want = gPay.want;
        cancel = gPay.cancel;
        fee = gPay.wantFee;
        gPay.want = gPay.cancel = false;
        if (gPay.active && now - gPay.madeMs > PAY_REQ_SECS * 1000 + PAY_GRACE_MS) gPay.active = false;
    }
    if (cancel && !want) {
        char id[sizeof(gPay.id)];
        {
            Mx m;
            if (!gPay.active || gPay.paid) return;
            strlcpy(id, gPay.id, sizeof(id));
        }
        // If the cancel fails the request may just have been paid: keep honouring it.
        if (gZend->cancel(id)) {
            Mx m;
            if (!strcmp(id, gPay.id)) gPay.active = false;
            Serial.println("[pay] QR closed, request cancelled on Zend");
        }
        return;
    }
    if (!want) return;
    char url[sizeof(gPay.url)] = "";
    uint32_t secs = 0;
    {
        Mx m;
        const uint32_t age = (now - gPay.madeMs) / 1000;
        if (gPay.active && !gPay.paid && gPay.fee == fee && age + PAY_REUSE_MIN_S <= PAY_REQ_SECS) {
            strlcpy(url, gPay.url, sizeof(url));
            secs = min(PAY_SHOW_MAX_S, PAY_REQ_SECS - age - 10);
        }
    }
    if (url[0]) {   // the visitor pressed '#' again: same QR
        payShowLocked(url, secs);
        return;
    }
    char ref[sizeof(gPay.ref)];
    {
        Mx m;
        snprintf(ref, sizeof(ref), "door-%lu-%lu", (unsigned long)evlog::bootCount(), (unsigned long)++gPay.counter);
    }
    ZendRequest r = gZend->request((float)fee, ref, "Door entry", PAY_REQ_SECS);
    if (!r.ok) {
        Serial.printf("[pay] Zend refused the payment request (%d): %s\n", gZend->lastStatus(), r.error.c_str());
        payFailLocked(gZend->lastStatus() <= 0 ? proto::PAY_OFFLINE : proto::PAY_ERROR);
        return;
    }
    if (r.url.length() > proto::PAY_URL_MAX || r.id.length() >= sizeof(gPay.id)) {
        Serial.printf("[pay] payment link too long for the QR (%u characters)\n", r.url.length());
        gZend->cancel(r.id);
        payFailLocked(proto::PAY_ERROR);
        return;
    }
    {
        Mx m;
        gPay.active = true;
        gPay.paid = false;
        gPay.fee = fee;
        gPay.madeMs = millis();
        strlcpy(gPay.id, r.id.c_str(), sizeof(gPay.id));
        strlcpy(gPay.ref, ref, sizeof(gPay.ref));
        strlcpy(gPay.url, r.url.c_str(), sizeof(gPay.url));
    }
    Serial.printf("[pay] request %s for NGN %lu: %s\n", r.id.c_str(), (unsigned long)fee, r.url.c_str());
    payShowLocked(r.url.c_str(), PAY_SHOW_MAX_S);
}

// A verified payment.received. Only the request on the screen, paid in full,
// once, opens the door. Anything else is logged and the owner is told to refund.
void payment(const ZendEvent& e) {
    bool match, enough;
    {
        Mx m;
        match = gPay.active && !gPay.paid && e.requestId == gPay.id && e.reference == gPay.ref;
        enough = (uint32_t)e.amountKobo >= gPay.fee * 100;
        if (match) gPay.paid = true;
    }
    Serial.printf("[pay] payment %s, %ld kobo, %s\n", e.requestId.c_str(), e.amountKobo,
                  !match ? "NOT the request on the screen" : enough ? "OK" : "TOO LITTLE");
    web::lock();
    if (!match) app::payRefused(evlog::PR_UNMATCHED, (uint32_t)e.amountKobo);
    else if (!enough) app::payRefused(evlog::PR_TOO_LITTLE, (uint32_t)e.amountKobo);
    else app::payGranted((uint32_t)e.amountKobo, (uint32_t)e.seq);
    web::unlock();
}

void task(void*) {
    uint32_t lastAnchor = 0;
    bool anchoredOnce = false;
    for (;;) {
        if (gReload) {
            gReload = false;
            loadCreds();
        }
        if (!gZend || !homenet::connected() || ESP.getFreeHeap() < MIN_HEAP) {
            gOnline = false;
            vTaskDelay(pdMS_TO_TICKS(gZend ? 1000 : 2000));
            continue;
        }
        payService();   // first: a visitor is waiting for the QR
        sendAlerts();
        sendBotOne();
        const uint32_t now = millis();
        uint32_t due;
        {
            Mx m;
            due = gAnchorDue;
        }
        if (!anchoredOnce || now - lastAnchor >= ANCHOR_EVERY_MS || (due && (int32_t)(now - due) >= 0)) {
            anchor();
            anchoredOnce = true;
            lastAnchor = now;
            Mx m;
            gAnchorDue = 0;
        }
        web::lock();
        const bool pay = app::payMode();
        web::unlock();
        bool busy;
        {
            Mx m;
            busy = gPay.want || gPay.cancel || gBotQueued || gQueued;
        }
        ZendEvent e;
        const bool got = gZend->next(e, busy ? 0 : pay ? POLL_WAIT_PAY_S : POLL_WAIT_S);
        const int st = gZend->lastStatus();
        gOnline = st == 200;
        if (gOnline) gLastOkMs = millis();
        if (st == 401 || st == 403) {
            Serial.println("[zend] Zend refused the device key: was this door removed in the Zend app? ('zend off')");
            vTaskDelay(pdMS_TO_TICKS(60000));
            continue;
        }
        if (!got) {
            if (!gOnline) vTaskDelay(pdMS_TO_TICKS(3000));
            continue;
        }
        gPrefs.putLong("after", gZend->cursor());   // never act on the same event twice
        if (e.type == "payment.received") payment(e);
        else if (e.type == "command") command(e);
        else if (e.type == "test") Serial.println("[zend] test event received from Zend");
    }
}

}  // namespace

void begin() {
    gMx = xSemaphoreCreateMutex();
    gPrefs.begin("atds_zend", false);
    loadCreds();
    evlog::setObserver(onEvent);
    xTaskCreatePinnedToCore(task, "zend", STACK, nullptr, 1, nullptr, 0);
    Serial.println(gZend ? "[zend] paired: alerts, remote lock, log anchoring and pay mode available (needs home WiFi)"
                         : "[zend] not paired ('zend key ...' and 'zend secret ...')");
}

bool paired() { return gKey[0] && gSecret[0]; }
bool online() { return gOnline && homenet::connected(); }

bool setKey(const char* key) {
    if (strncmp(key, "zdevice_", 8) || strlen(key) >= sizeof(gKey)) return false;
    gPrefs.putString("key", key);
    gPrefs.remove("after");
    gReload = true;
    return true;
}

bool setSecret(const char* secret) {
    if (strncmp(secret, "zdsig_", 6) || strlen(secret) >= sizeof(gSecret)) return false;
    gPrefs.putString("secret", secret);
    gReload = true;
    return true;
}

void forget() {
    gPrefs.clear();
    gKey[0] = gSecret[0] = 0;
    gReload = true;
}

bool setBotKey(const char* key) {
    if (key[0] && (strncmp(key, "zbot_", 5) || strlen(key) >= sizeof(gBotKey))) return false;
    gPrefs.putString("bot", key);
    gReload = true;
    return true;
}

bool setNotify(const char* handles) {
    if (strlen(handles) > 70) return false;
    for (const char* p = handles; *p; p++)
        if (!(isalnum((unsigned char)*p) || strchr("._,@ ", *p))) return false;
    gPrefs.putString("notify", handles);
    gReload = true;
    return true;
}

bool setTz(int minutes) {
    if (minutes < -720 || minutes > 840) return false;
    gPrefs.putInt("tz", minutes);
    gReload = true;
    return true;
}

void testAlert() { queueAlert(K_TEST, "Hello from your door. Alerts are working."); }
void alert(AlertKind k, const char* text) { queueAlert(k, text); }

void payWanted(uint32_t feeNgn) {
    Mx m;
    gPay.want = true;
    gPay.wantFee = feeNgn;
}

void payCancel() {
    Mx m;
    gPay.cancel = true;
}

void printStatus() {
    Serial.printf("Zend: %s, %s", paired() ? "paired" : "not paired",
                  !homenet::connected() ? "no home WiFi" : online() ? "online" : "not reachable");
    if (gLastOkMs) Serial.printf(", last contact %lu s ago", (unsigned long)((millis() - gLastOkMs) / 1000));
    Serial.printf(", %u alert(s) waiting\n", gQueued);
    Mx m;
    Serial.printf("bot: %s, notifies:", !gBotKey[0] ? "not set" : gBotBad ? "KEY REFUSED (expired?)" : "set");
    for (auto& h : gNotify)
        if (h[0]) Serial.printf(" @%s", h);
    Serial.printf("%s, time zone UTC%+d:%02d, %u message(s) waiting\n", gNotify[0][0] ? "" : " nobody",
                  gTzMin / 60, abs(gTzMin % 60), gBotQueued);
}

void statusJson(String& out) {
    Mx m;
    out += String("\"zend\":{\"paired\":") + (paired() ? "true" : "false") + ",\"online\":" +
           (online() ? "true" : "false") + ",\"bot\":\"" + (!gBotKey[0] ? "off" : gBotBad ? "bad" : "on") +
           "\",\"notify\":\"";
    for (uint8_t i = 0; i < MAX_NOTIFY; i++)
        if (gNotify[i][0]) out += String(i ? ",@" : "@") + gNotify[i];   // handles: a-z 0-9 . _ only
    out += "\"}";
}

// Door thread, lock held, right after the record is written.
void onEvent(uint8_t ev, uint8_t slot, uint8_t detail, uint32_t arg1) {
    if (!gMx) return;
    char b[200], at[12], money[16];
    wallClock(at, sizeof(at));
    const char* when = at[0] ? " at " : "";
    switch (ev) {
        case evlog::EV_GRANTED: {   // home mode: card + PIN
            char name[24];
            web::cardName(slot, name, sizeof(name));
            if (!name[0]) snprintf(name, sizeof(name), "Card %u", slot + 1);
            snprintf(b, sizeof(b), "%s opened the door%s%s%s.", name, when, at, detail ? " (PIN from the phone)" : "");
            queueBot(b);
            gLastEntryPaid = false;
            break;
        }
        case evlog::EV_PAY_ENTRY:
            naira(arg1, money, sizeof(money));
            snprintf(b, sizeof(b), "Someone paid %s%s%s. The door is opening for them.", money, when, at);
            queueBot(b);
            gLastEntryPaid = true;
            gLastEntryKobo = arg1;
            strlcpy(gLastEntryAt, at, sizeof(gLastEntryAt));
            break;
        case evlog::EV_LATCH_RELEASED:
            if (gLastEntryPaid && !detail) {
                naira(gLastEntryKobo, money, sizeof(money));
                snprintf(b, sizeof(b), "Nobody went in after the %s payment%s%s. The door locked again.", money,
                         gLastEntryAt[0] ? " at " : "", gLastEntryAt);
                queueBot(b);
            }
            gLastEntryPaid = false;
            break;
        case evlog::EV_PAY_REFUSED:
            naira(arg1, money, sizeof(money));
            snprintf(b, sizeof(b), "%s was paid%s%s but nobody was let in (%s). Please refund them in Zend.", money,
                     when, at,
                     detail == evlog::PR_ALARM ? "the alarm was on"
                     : detail == evlog::PR_NOT_PAY_MODE ? "the door is in home mode"
                     : detail == evlog::PR_TOO_LITTLE ? "less than the fee"
                                                      : "it wasn't for the QR on the screen");
            queueAlert(K_PAY, b);
            break;
        case evlog::EV_ALARM: queueAlert(K_ALARM, alarmText(detail)); break;
        case evlog::EV_LOCKOUT:
            snprintf(b, sizeof(b), "Several wrong PINs were typed at your door. The keypad is paused for %lu s.",
                     (unsigned long)arg1);
            queueAlert(K_LOCKOUT, b);
            break;
        case evlog::EV_FAULT: queueAlert(K_FAULT, "The lock had trouble moving. Please check the door."); break;
        case evlog::EV_OTA_ROLLED_BACK:
        case evlog::EV_OTA_FAIL: queueAlert(K_UPDATE, "A software update for your door did not go through."); break;
        case evlog::EV_LOG_ROLLBACK: queueAlert(K_LOG, "Your door's history looks shorter than it should. Please check it."); break;
        case evlog::EV_WIPE: queueAlert(K_WIPE, "All cards and the PIN were removed from your door."); break;
        default: break;
    }
    switch (ev) {   // worth anchoring soon
        case evlog::EV_GRANTED:
        case evlog::EV_PAY_ENTRY:
        case evlog::EV_PAY_REFUSED:
        case evlog::EV_MODE:
        case evlog::EV_ALARM:
        case evlog::EV_ALARM_CLEARED:
        case evlog::EV_CARD_ADDED:
        case evlog::EV_CARD_REMOVED:
        case evlog::EV_PIN_CHANGED:
        case evlog::EV_WIPE:
        case evlog::EV_TIME_SET: {
            Mx m;
            if (!gAnchorDue) gAnchorDue = (millis() + ANCHOR_SOON_MS) | 1;
            break;
        }
        default: break;
    }
}

}  // namespace zendlink
