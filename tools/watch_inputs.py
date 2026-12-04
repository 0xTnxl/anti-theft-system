#!/usr/bin/env python3
"""Record every interior input while someone presses switches, taps and waves.

    pio run -e interior_selftest -t upload --upload-port $(python3 tools/find_port.py interior)
    ~/.platformio/penv/bin/python tools/watch_inputs.py              # 5 minutes
    ~/.platformio/penv/bin/python tools/watch_inputs.py --minutes 2

Prints each change as it happens (SW1, SW2, reed, SW-420, PIR, encoder) and a
summary of which parts reacted at the end. Ctrl-C stops early.
"""
import argparse
import os
import re
import subprocess
import sys
import time

import serial

LINE = re.compile(r"SW1/locked (\S+)\s+SW2/unlocked (\S+)\s+REED (\S+)\s+SW-420 (\S+)(\(edge\))?\s+PIR (\S+)\s+encoder (-?\d+)")


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--minutes", type=float, default=5)
    ap.add_argument("--port")
    a = ap.parse_args()
    port = a.port or subprocess.run([sys.executable, os.path.join(os.path.dirname(__file__), "find_port.py"), "interior"],
                                    capture_output=True, text=True).stdout.strip().splitlines()[-1:]
    if isinstance(port, list):
        if not port:
            sys.exit("interior board not found on USB")
        port = port[0]
    s = serial.Serial(port, 115200, timeout=0.2)
    s.dtr = s.rts = False
    time.sleep(1)
    s.write(b"\nmonitor\n")
    print(f"recording {port} for {a.minutes:g} min: press SW1, SW2, move the magnet at the reed, "
          "turn the shaft, tap the SW-420, wave at the PIR")
    seen = {"SW1": False, "SW2": False, "reed": False, "SW-420": False, "PIR": False, "encoder": False}
    first, prev, buf, t0 = None, None, "", time.time()
    try:
        while time.time() - t0 < a.minutes * 60:
            buf += s.read(4096).decode(errors="replace")
            while "\n" in buf:
                line, buf = buf.split("\n", 1)
                m = LINE.search(line)
                if not m:
                    continue
                sw1, sw2, reed, vib, edge, pir, enc = m.groups()
                cur = (sw1, sw2, reed, vib, bool(edge), pir, int(enc))
                if first is None:
                    first = cur
                if prev is None or cur[:6] != prev[:6] or abs(cur[6] - prev[6]) >= 50:
                    print(f"{time.time() - t0:6.1f}s  SW1 {sw1:8} SW2 {sw2:8} reed {reed:6} SW-420 {vib}{' knock' if edge else '      '} "
                          f"PIR {pir:4} encoder {enc}", flush=True)
                for k, i in (("SW1", 0), ("SW2", 1), ("reed", 2), ("SW-420", 4), ("PIR", 5)):
                    if cur[i] != first[i] or (k == "SW-420" and cur[4]):
                        seen[k] = True
                if abs(cur[6] - first[6]) >= 50:
                    seen["encoder"] = True
                prev = cur
    except KeyboardInterrupt:
        pass
    s.write(b"x\n")
    print("\nreacted: " + ", ".join(k for k, v in seen.items() if v))
    print("never changed: " + (", ".join(k for k, v in seen.items() if not v) or "none"))


if __name__ == "__main__":
    main()
