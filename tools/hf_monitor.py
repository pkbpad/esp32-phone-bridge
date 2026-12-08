"""
Watches the ESP32 hands-free test firmware (firmware/hfp_hf) over serial and, if asked, takes one call:
answers after a few rings, lets the firmware echo the caller's voice back, then hangs up.

  python tools/hf_monitor.py --port COM13 --reset --seconds 12        # just show the boot log
  python tools/hf_monitor.py --port COM13 --auto --timeout 900        # wait for a call and take it

Everything is written to out/hf_monitor.log. Phone numbers are masked before they are printed or
logged (only the length and the last two digits are kept).
"""
import argparse
import os
import re
import sys
import time

import serial

HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ANSI = re.compile(r"\x1b\[[0-9;?]*[A-Za-z]")
NUMBER = re.compile(r"\+?\d[\d\- ]{5,}\d")


def mask(m):
    digits = re.sub(r"\D", "", m.group(0))
    return f"<number, {len(digits)} digits, ends {digits[-2:]}>"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", default="COM13")
    ap.add_argument("--reset", action="store_true", help="restart the board first, to see its boot log")
    ap.add_argument("--seconds", type=float, default=0, help="stop after this long (0 = use --timeout)")
    ap.add_argument("--auto", action="store_true", help="answer one call, hold it, hang up, then stop")
    ap.add_argument("--answer-after", type=int, default=2, help="rings before answering")
    ap.add_argument("--talk", type=float, default=25, help="seconds to stay on the call")
    ap.add_argument("--timeout", type=float, default=900)
    a = ap.parse_args()

    ser = serial.Serial()
    ser.port, ser.baudrate, ser.timeout = a.port, 115200, 0.2
    ser.dtr = ser.rts = False          # do not restart the board just by opening the port
    ser.open()
    if a.reset:
        ser.rts = True
        time.sleep(0.15)
        ser.rts = False

    os.makedirs(os.path.join(HERE, "out"), exist_ok=True)
    log = open(os.path.join(HERE, "out", "hf_monitor.log"), "a", encoding="utf-8")
    log.write(f"\n===== {time.strftime('%Y-%m-%d %H:%M:%S')} {' '.join(sys.argv[1:])}\n")

    s = {"linked": False, "rings": 0, "number": False, "answered_at": None, "audio": None,
         "audio_at": None, "hung_up": False, "ended": False, "bad": []}
    t0, buf = time.time(), b""
    limit = a.seconds or a.timeout

    def send(cmd):
        ser.write((cmd + "\r\n").encode())
        note(f">>> sent '{cmd}'")

    def note(text):
        line = f"{time.time() - t0:7.1f}s  {text}"
        print(line, flush=True)
        log.write(line + "\n")
        log.flush()

    while time.time() - t0 < limit:
        buf += ser.read(4096)
        *lines, buf = buf.split(b"\n")
        for raw in lines:
            text = ANSI.sub("", raw.decode("utf-8", "replace")).rstrip()
            if not text:
                continue
            text = NUMBER.sub(mask, text) if "number" in text.lower() else text
            note(text)
            if "slc_connected" in text:
                s["linked"] = True
            if "connection state disconnected" in text:
                s["linked"] = False
            if "RING_IND_EVT" in text:
                s["rings"] += 1
            if "clip number" in text and "NULL" not in text:
                s["number"] = True
            if "--audio state connected" in text:
                s["audio"] = "wideband (mSBC, 16 kHz)" if "msbc" in text else "narrowband (CVSD, 8 kHz)"
                s["audio_at"] = s["audio_at"] or time.time()
            if "fail to send audio data" in text or "Guru Meditation" in text or "abort()" in text:
                s["bad"].append(text[:120])
            if s["answered_at"] and "NO call in progress" in text:
                s["ended"] = True
        if a.auto:
            if s["rings"] >= a.answer_after and not s["answered_at"]:
                send("ac")
                s["answered_at"] = time.time()
            if s["answered_at"] and not s["hung_up"] and time.time() - s["answered_at"] > a.talk:
                send("rc")
                s["hung_up"] = True
            if s["ended"]:
                time.sleep(1.5)
                break

    note("----- summary -----")
    note(f"phone linked for calls : {'yes' if s['linked'] or s['rings'] else 'no'}")
    note(f"rings seen             : {s['rings']}")
    note(f"caller number received : {'yes' if s['number'] else 'no'}")
    note(f"answered by the board  : {'yes' if s['answered_at'] else 'no'}")
    note(f"call audio             : {s['audio'] or 'none'}")
    note(f"hung up by the board   : {'yes' if s['hung_up'] else 'no'}; call ended: {'yes' if s['ended'] else 'no'}")
    note(f"problems               : {len(s['bad'])} {s['bad'][:3] if s['bad'] else ''}")
    ser.close()


if __name__ == "__main__":
    main()
