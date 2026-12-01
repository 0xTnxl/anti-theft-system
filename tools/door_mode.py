#!/usr/bin/env python3
"""Switch the door between home mode and pay mode.

    python3 tools/door_mode.py status
    python3 tools/door_mode.py home
    python3 tools/door_mode.py pay --fee 500        # NGN 50 to 100,000

Over WiFi (default): this PC must be on the ATDS-Door WiFi; asks for the app
admin password (or set ATDS_ADMIN_PASSWORD). Same as app > Settings > Door mode.
Over USB: add --serial auto (sends the interior console command 'mode ...').

Switching is local only on purpose: the Zend app can never change the mode.
Pay mode needs the door linked to Zend and on the home WiFi (docs/ZEND.md).
"""
import argparse
import getpass
import os
import sys
import time
import urllib.parse

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from door_client import Door, DoorError  # noqa: E402


def over_serial(port, line):
    import subprocess
    import serial
    if port == "auto":
        out = subprocess.run([sys.executable, os.path.join(os.path.dirname(__file__), "find_port.py"), "interior"],
                             capture_output=True, text=True)
        port = out.stdout.strip().splitlines()[-1] if out.returncode == 0 and out.stdout.strip() else ""
        if not port:
            sys.exit("interior board not found on USB")
    s = serial.Serial(port, 115200, timeout=0.3)
    s.dtr = s.rts = False
    time.sleep(0.3)
    s.reset_input_buffer()
    s.write(b"\n" + line.encode() + b"\n")
    end, buf = time.time() + 3, b""
    while time.time() < end:
        buf += s.read(4096)
    for l in buf.decode(errors="replace").splitlines():
        if "mode" in l.lower() or "fee" in l.lower() or "zend" in l.lower():
            print(l)


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0],
                                 formatter_class=argparse.RawDescriptionHelpFormatter, epilog=__doc__)
    ap.add_argument("mode", choices=["status", "home", "pay"])
    ap.add_argument("--fee", type=int, help="pay mode fee in naira")
    ap.add_argument("--serial", help="use the USB console instead of WiFi ('auto' finds the interior)")
    ap.add_argument("--host", default="192.168.4.1")
    a = ap.parse_args()
    if a.mode == "pay" and a.fee is not None and not 50 <= a.fee <= 100000:
        sys.exit("the fee must be 50 to 100,000 naira")

    if a.serial:
        over_serial(a.serial, "mode" if a.mode == "status" else
                    "mode home" if a.mode == "home" else f"mode pay {a.fee or ''}".strip())
        return 0

    door = Door(a.host)
    try:
        door.login(os.environ.get("ATDS_ADMIN_PASSWORD") or getpass.getpass("App admin password: "))
        if a.mode != "status":
            body = {"a": "mode", "mode": a.mode}
            if a.mode == "pay":
                body["fee"] = a.fee or door.call("GET", "/api/status").get("fee", 500)
            r = door.call("POST", "/api/action", urllib.parse.urlencode(body).encode())
            print(("OK: " if r.get("ok") else "FAILED: ") + str(r.get("msg")))
            if not r.get("ok"):
                return 1
        s = door.call("GET", "/api/status")
    except DoorError as e:
        sys.exit(str(e))
    if "mode" not in s:
        sys.exit("this door's firmware has no pay mode yet: flash the current interior build")
    z = s.get("zend", {})
    print(f"mode: {s['mode'].upper()}" + (f", fee NGN {s['fee']:,}" if s["mode"] == "pay" else ""))
    print(f"lock: {s.get('lock')}, door: {s.get('door')}, Zend: "
          f"{'online' if z.get('online') else 'linked, offline' if z.get('paired') else 'not linked'}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
