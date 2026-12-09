"""
Talks to the bephone board over its serial console: shows what it logs, can send commands, and can
arm the assistant for a supervised test call.

  python tools/board.py --reset --seconds 20                 # restart the board and show its start-up
  python tools/board.py --send selftest --until "self-test (PASSED|FAILED)" --seconds 90
  python tools/board.py --arm --until "call over" --seconds 900   # answer the next call, then stop

Everything shown is also appended to out/board.log. Long digit runs (phone numbers) are masked first.
"""
import argparse
import os
import re
import sys
import time

import serial

HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ANSI = re.compile(r"\x1b\[[0-9;?]*[A-Za-z]")
NUMBER = re.compile(r"(?<![\(\d.])\+?\d[\d\- ]{7,}\d")
# a secret typed as a console command is echoed by the board: it must not reach the screen or the log
SECRET = re.compile(r"(\bset\s+(?:tg_token|tg_chat|api_key|wifi_pass2?|allow)\s+)\S.*|\b\d{6,}:[A-Za-z0-9_-]{30,}")


def mask(m):
    digits = re.sub(r"\D", "", m.group(0))
    return f"<number, {len(digits)} digits>" if len(digits) >= 9 else m.group(0)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", default="COM13")
    ap.add_argument("--reset", action="store_true", help="restart the board first")
    ap.add_argument("--send", action="append", default=[], help="console command to send (repeatable)")
    ap.add_argument("--arm", action="store_true", help="'auto on' at the start and 'auto off' at the end")
    ap.add_argument("--until", help="stop when a line matches this pattern")
    ap.add_argument("--linger", type=float, default=0, help="keep going this many seconds after --until matched")
    ap.add_argument("--seconds", type=float, default=30)
    ap.add_argument("--quiet", help="hide lines matching this pattern (they are still logged)")
    a = ap.parse_args()

    ser = serial.Serial()
    ser.port, ser.baudrate, ser.timeout = a.port, 115200, 0.2
    ser.dtr = ser.rts = False              # do not restart the board just by opening the port
    ser.open()
    if a.reset:
        ser.rts = True
        time.sleep(0.15)
        ser.rts = False
    os.makedirs(os.path.join(HERE, "out"), exist_ok=True)
    log = open(os.path.join(HERE, "out", "board.log"), "a", encoding="utf-8")
    log.write(f"\n===== {time.strftime('%Y-%m-%d %H:%M:%S')} {' '.join(sys.argv[1:])}\n")

    sends = (["auto on"] if a.arm else []) + a.send
    until = re.compile(a.until) if a.until else None
    quiet = re.compile(a.quiet) if a.quiet else None
    t0, buf, hit, stop_at = time.time(), b"", False, 0
    next_send = t0 + (6 if a.reset else 0.5)
    try:
        while time.time() - t0 < a.seconds and not hit:
            if sends and time.time() >= next_send:
                ser.write((sends.pop(0) + "\r").encode())
                next_send = time.time() + 0.7
            buf += ser.read(4096)
            *lines, buf = buf.split(b"\n")
            for raw in lines:
                text = ANSI.sub("", raw.decode("utf-8", "replace")).rstrip()
                text = NUMBER.sub(mask, SECRET.sub(lambda m: (m.group(1) or "") + "<hidden>", text))
                if not text:
                    continue
                line = f"{time.time() - t0:7.1f}s  {text}"
                log.write(line + "\n")
                if not (quiet and quiet.search(text)):
                    print(line, flush=True)
                if until and not sends and not stop_at and until.search(text):
                    stop_at = time.time() + a.linger
            if stop_at and time.time() >= stop_at:
                hit = True
    finally:
        if a.arm:
            ser.write(b"auto off\r")
            time.sleep(0.5)
        log.flush()
        ser.close()
    if until:
        print("----- stopped: " + ("the awaited line appeared" if hit else f"nothing matched within {a.seconds:.0f} s"))


if __name__ == "__main__":
    main()
