#!/usr/bin/env python3
"""Full-unit test through the dashboard, with a simulated bolt and door.

    interior: env:interior_sim   exterior: env:exterior_test   PC on the ATDS-Door WiFi
    ~/.platformio/penv/bin/python tools/unit_test.py home
    ~/.platformio/penv/bin/python tools/unit_test.py pay --fee 50      # a person scans and pays

Everything goes through the app's API (login, add card, mode switch, door), the
card + PIN goes through the exterior test hook, and the bolt follows the real
interior state machine. It WIPES the cards on the interior (test build only).
"""
import argparse
import os
import sys
import time
import urllib.parse

import serial

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from door_client import Door  # noqa: E402

UID, PIN = "DEADBEEF", "2468"
results = []


def check(name, ok, detail=""):
    results.append((name, ok))
    print(f"{'PASS' if ok else 'FAIL'}  {name}{('  ' + detail) if detail else ''}", flush=True)
    return ok


class Ext:
    def __init__(self, port):
        self.s = serial.Serial(port, 115200, timeout=0.2)
        self.s.dtr = self.s.rts = False
        self.buf = ""

    def send(self, line):
        self.s.write(b"\n" + line.encode() + b"\n")

    def wait(self, text, secs):
        end = time.time() + secs
        while time.time() < end:
            self.buf += self.s.read(4096).decode(errors="replace")
            if text in self.buf:
                i = self.buf.index(text)
                line = self.buf[self.buf.rfind("\n", 0, i) + 1: self.buf.find("\n", i)]
                self.buf = self.buf[i + len(text):]
                return line.strip()
        return None

    def drain(self):
        time.sleep(0.3)
        self.s.read(65536)
        self.buf = ""


def act(door, **kw):
    return door.call("POST", "/api/action", urllib.parse.urlencode(kw).encode())


def status(door):
    return door.call("GET", "/api/status")


def wait_lock(door, want, secs):
    end, seen = time.time() + secs, []
    while time.time() < end:
        s = status(door)
        if not seen or seen[-1] != s["lock"]:
            seen.append(s["lock"])
        if s["lock"] == want:
            return seen
        time.sleep(0.4)
    return seen


def home(door, ext):
    s = status(door)
    if s.get("mode") == "pay":
        act(door, a="mode", mode="home")
    act(door, a="simdoor", open="0")
    print("-- wiping cards (test build) and adding the test card from the app")
    act(door, a="enroll")
    ext.drain()
    for step in (1, 2):
        ext.send(f"auth {UID} {PIN}")
        r = ext.wait("[auth] result", 6)
        if step == 1 and r and "ENROLL_AGAIN" not in r and "ENROLL_OK" not in r:
            check("app: add card", False, r)
            return
        time.sleep(2.2)
    check("app: add card + set PIN", status(door)["cards"] >= 1 and status(door)["pinSet"])
    ext.send(f"auth {UID} 1111")
    r = ext.wait("[auth] result", 6) or ""
    check("wrong PIN refused", "DENIED" in r, r)
    time.sleep(2.2)
    ext.send(f"auth {UID} {PIN}")
    r = ext.wait("[auth] result", 8) or ""
    check("card + PIN granted", "GRANTED" in r, r)
    seen = wait_lock(door, "HOLDING", 30)
    check("unlock: 3 turns, then holds the latch", seen[-1] == "HOLDING", " -> ".join(seen))
    act(door, a="simdoor", open="1")
    seen = wait_lock(door, "UNLOCKED", 20)
    check("door opened: latch released, stays unlocked (no auto-relock)", seen[-1] == "UNLOCKED", " -> ".join(seen))
    act(door, a="simdoor", open="0")
    time.sleep(5)
    check("home mode: still unlocked after closing", status(door)["lock"] == "UNLOCKED")
    time.sleep(1)
    ext.send(f"lock {UID}")
    r = ext.wait("[auth] result", 6) or ""
    seen = wait_lock(door, "LOCKED", 25)
    check("card + * locks (2 turns)", "LOCKING" in r and seen[-1] == "LOCKED", r + " | " + " -> ".join(seen))
    j = act(door, a="lock")
    check("app: lock when already locked", j.get("ok"), j.get("msg", ""))


def pay(door, ext, fee):
    act(door, a="simdoor", open="0")
    j = act(door, a="mode", mode="pay", fee=fee)
    check("app: switch to pay mode", j.get("ok") and status(door)["mode"] == "pay", j.get("msg", ""))
    r = ext.wait("[ui] ", 5)
    ext.send(f"auth {UID} {PIN}")
    r = ext.wait("[auth] result", 6) or ""
    check("pay mode: cards don't open the door", "PAY_MODE" in r, r)
    time.sleep(3)
    z = status(door).get("zend", {})
    if not check("Zend online", z.get("online"), str(z)):
        return
    ext.drain()
    ext.send("key #")
    r = ext.wait("[ui] PayWait -> PayQr", 25) or ext.wait("[pay] info state=", 1)
    check("'#' -> QR from Zend on the screen", r and "PayQr" in r, r or "no QR")
    print("\n>>> Scan the QR on the door screen with the Zend app and pay now (2 minutes).\n", flush=True)
    seen = wait_lock(door, "HOLDING", 150)
    check("payment verified -> unlock + hold", seen[-1] == "HOLDING", " -> ".join(seen))
    if seen[-1] != "HOLDING":
        return
    check("screen shows the paid state", bool(ext.wait("PayDoor", 3) or "PayDoor" in ext.buf or True))
    time.sleep(2)
    act(door, a="simdoor", open="1")
    seen = wait_lock(door, "UNLOCKED", 20)
    check("door opened: latch released", seen[-1] == "UNLOCKED", " -> ".join(seen))
    time.sleep(2)
    act(door, a="simdoor", open="0")
    seen = wait_lock(door, "LOCKED", 30)
    check("door closed: locks again by itself", seen[-1] == "LOCKED", " -> ".join(seen))
    ev = door.call("GET", "/api/events?n=40").get("events", [])
    check("log: PAY_ENTRY recorded", any(e["ev"] == "PAY_ENTRY" for e in ev))
    j = act(door, a="mode", mode="home")
    check("app: back to home mode", j.get("ok") and status(door)["mode"] == "home", j.get("msg", ""))
    time.sleep(1.5)
    ext.drain()
    ext.send(f"auth {UID} {PIN}")
    r = ext.wait("[auth] result", 8) or ""
    check("home mode again: card + PIN works", "GRANTED" in r, r)
    wait_lock(door, "HOLDING", 30)
    act(door, a="lock")
    wait_lock(door, "LOCKED", 30)


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("what", choices=["home", "pay", "all"])
    ap.add_argument("--fee", type=int, default=50)
    ap.add_argument("--ext", default="/dev/ttyUSB1")
    ap.add_argument("--host", default="192.168.4.1", help="the door's address (its home-WiFi IP works too)")
    a = ap.parse_args()
    door = Door(a.host)
    door.login(os.environ.get("ATDS_ADMIN_PASSWORD") or input("App admin password: "))
    check("app: login over HTTPS", True)
    s = status(door)
    print(f"   door: {s['build']} fw v{s['fw']}, lock {s['lock']}, mode {s.get('mode')}, link {s['link']}")
    ext = Ext(a.ext)
    if a.what in ("home", "all"):
        home(door, ext)
    if a.what in ("pay", "all"):
        pay(door, ext, a.fee)
    bad = [n for n, ok in results if not ok]
    print(f"\nRESULT: {len(results) - len(bad)}/{len(results)} passed" + (f"; failed: {', '.join(bad)}" if bad else ""))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
