#!/usr/bin/env python3
"""Exterior-only pay test with real Zend: no interior needed.

Asks Zend for a payment as the door, shows its QR on the exterior screen,
waits for the payment, and checks Zend's signature the way the interior does
before it would unlock.

    pio run -e exterior_test -t upload --upload-port $(python3 tools/find_port.py exterior)
    ~/.platformio/penv/bin/python tools/pay_demo.py              # NGN 50
    ~/.platformio/penv/bin/python tools/pay_demo.py --fee 100 --minutes 5

Needs the device file from `zend device pair "Front door"` (~/.zend/devices/front-door.json).
Real money moves (to the door's owner). Ctrl-C cancels the request.
"""
import argparse
import hashlib
import hmac
import json
import os
import subprocess
import sys
import time
import urllib.error
import urllib.request

API = "https://api.usezend.app"


def call(key, method, path, body=None, timeout=40):
    req = urllib.request.Request(API + path, method=method, data=json.dumps(body).encode() if body is not None else None,
                                 headers={"Authorization": "Bearer " + key, "Content-Type": "application/json"})
    try:
        with urllib.request.urlopen(req, timeout=timeout) as r:
            return json.loads(r.read() or b"{}")
    except urllib.error.HTTPError as e:
        sys.exit(f"Zend said {e.code}: {e.read().decode(errors='replace')[:300]}")


def verified(secret, e):
    want = hmac.new(secret.encode(), e["signed"].encode(), hashlib.sha256).hexdigest()
    data_ok = e["signed"].rsplit("|", 1)[-1] == hashlib.sha256((e.get("data_raw") or "").encode()).hexdigest()
    return hmac.compare_digest(want, e.get("sig", "")) and data_ok


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0],
                                 formatter_class=argparse.RawDescriptionHelpFormatter, epilog=__doc__)
    ap.add_argument("--fee", type=int, default=50)
    ap.add_argument("--minutes", type=int, default=10, help="how long the QR stays valid")
    ap.add_argument("--device", default=os.path.expanduser("~/.zend/devices/front-door.json"))
    ap.add_argument("--port", help="exterior serial port (default: tools/find_port.py exterior)")
    ap.add_argument("--style", type=int, choices=range(4), help="QR style: 0 normal, 1 inverted, 2 compact (default), 3 compact inverted")
    ap.add_argument("--contrast", type=int, help="screen brightness while the QR shows, 0-255 (default 32)")
    a = ap.parse_args()
    import serial
    d = json.load(open(a.device))
    port = a.port
    if not port:
        f = subprocess.run([sys.executable, os.path.join(os.path.dirname(__file__), "find_port.py"), "exterior"],
                           capture_output=True, text=True)
        lines = f.stdout.strip().splitlines()
        if f.returncode != 0 or not lines:
            sys.exit("The exterior board is not on USB: " + (f.stdout + f.stderr).strip().splitlines()[0]
                     + "\nPlug it into the PC (a data cable), then run this again.")
        port = lines[-1]
    s = serial.Serial(port, 115200, timeout=0.3)
    s.dtr = s.rts = False

    after = call(d["deviceKey"], "GET", "/api/v1/device/events?wait=0").get("next")   # only new events
    ref = f"door-demo-{int(time.time())}"
    r = call(d["deviceKey"], "POST", "/api/v1/device/requests",
             {"amount_ngn": a.fee, "reference": ref, "note": "Door entry (test)", "expires_in_secs": a.minutes * 60})
    print(f"{r['amount_label']} request {r['id']}, valid {a.minutes} min: {r['url']}")
    # find_port.py resets the board while reading its MAC: wait for it to boot,
    # then send the code until the board confirms it is showing THIS link.
    boot_end = time.time() + 6
    while time.time() < boot_end and b"[link]" not in s.read(4096):
        pass
    if a.style is not None:
        s.write(f"\nqrstyle {a.style}\n".encode())
        time.sleep(0.3)
    if a.contrast is not None:
        s.write(f"\ncontrast {a.contrast}\n".encode())
        time.sleep(0.3)
    shown, errs = [], []
    for _ in range(5):
        s.reset_input_buffer()
        s.write(f"\nqr {a.fee} {r['url']} {a.minutes * 60}\n".encode())
        end, out = time.time() + 2.5, ""
        while time.time() < end:
            out += s.read(4096).decode(errors="replace")
        rid = r["url"].rsplit("/", 1)[-1]
        shown = [l for l in out.splitlines() if "[test] qr shown " + rid in l]
        errs = [l for l in out.splitlines() if "failed I2C" in l]
        if shown:
            break
    if not shown:
        sys.exit("The exterior did not confirm the new code (is env:exterior_test flashed?). Request left to expire.")
    print(f"screen: showing {rid} for {a.minutes} min")
    if errs:
        print("WARNING: the screen is losing I2C writes (check SDA GPIO21 / SCL GPIO22): " + errs[0])
    print("Scan the QR with the Zend app: hold the phone 10-15 cm away and zoom in 2-3x (not close up).")
    print("Not scanning? In another terminal try styles live: echo 'qrstyle 3' > " + port + "  (0-3), 'contrast 8'")
    print("Waiting for the payment...")

    deadline = time.time() + a.minutes * 60 + 60
    try:
        while time.time() < deadline:
            q = "/api/v1/device/events?wait=25" + (f"&after={after}" if after is not None else "")
            res = call(d["deviceKey"], "GET", q, timeout=45)
            after = res.get("next", after)
            for e in res.get("events", []):
                if e.get("type") != "payment.received":
                    continue
                data = json.loads(e.get("data_raw") or "{}")
                ok = verified(d["signingSecret"], e)
                match = data.get("request_id") == r["id"] and data.get("reference") == ref
                enough = data.get("amount_kobo", 0) >= a.fee * 100
                print(f"payment.received: signature {'OK' if ok else 'BAD'}, "
                      f"{'matches the QR' if match else 'NOT this QR'}, {data.get('amount_kobo', 0) / 100:.0f} NGN "
                      f"({'enough' if enough else 'too little'}), method {data.get('method')}")
                if ok and match and enough:
                    s.write(b"\npaid\n")   # the real interior sends this over the secure link
                    print("RESULT: PASS. The interior would unlock now (unlock, hold, relock).")
                    return 0
    except KeyboardInterrupt:
        pass
    call(d["deviceKey"], "POST", f"/api/v1/device/requests/{r['id']}/cancel", {})
    print("RESULT: no payment. Request cancelled.")
    return 1


if __name__ == "__main__":
    sys.exit(main())
