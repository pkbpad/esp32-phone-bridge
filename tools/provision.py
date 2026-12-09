"""
Puts the settings the bephone firmware needs onto the board, over its serial console:
Wi-Fi name and password, the Mistral key, the owner's name and place, and the allow list.

  python tools/provision.py --port COM13 --ssid NAME --password PASSWORD
  python tools/provision.py --telegram      # only the Telegram bot token and chat, from the environment

The Mistral key is read from the file named by MISTRAL_KEY_FILE, or "key_file" in config.json, or
~/.mistral.key; the owner, place and allow list from config.json (see config.example.json). Nothing secret is printed,
and nothing is written into the project folder: the values live only in the board's flash.
"""
import argparse
import json
import os
import sys
import time

import serial

HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DEFAULTS = {"owner": "the owner", "place": "India"}       # same as bephone/ai.py


def quote(value):
    """Quotes a value for the board's console when it holds spaces, quotes or backslashes."""
    if not any(c in value for c in ' "\\'):
        return value
    return '"' + value.replace("\\", "\\\\").replace('"', '\\"') + '"'


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", default="COM13")
    ap.add_argument("--ssid")
    ap.add_argument("--password")
    ap.add_argument("--ssid2", help="a second Wi-Fi network, used when the first cannot be reached")
    ap.add_argument("--password2")
    ap.add_argument("--no-restart", action="store_true")
    ap.add_argument("--telegram", action="store_true",
                    help="store only the Telegram bot token and chat, taken from the environment "
                         "variables TELEGRAM_BOT_TOKEN and TELEGRAM_CHAT_ID")
    a = ap.parse_args()

    if a.telegram:
        token, chat = os.environ.get("TELEGRAM_BOT_TOKEN", ""), os.environ.get("TELEGRAM_CHAT_ID", "")
        if not token or not chat:
            sys.exit("set TELEGRAM_BOT_TOKEN and TELEGRAM_CHAT_ID in the environment first")
        settings = [("tg_token", token.strip()), ("tg_chat", chat.strip())]
        a.no_restart = True                # the board uses them at once
    else:
        conf = dict(DEFAULTS)
        path = os.path.join(HERE, "config.json")
        if os.path.exists(path):
            with open(path, encoding="utf-8") as f:
                conf.update(json.load(f))
        key_file = os.environ.get("MISTRAL_KEY_FILE") or conf.get("key_file") or \
            os.path.join(os.path.expanduser("~"), ".mistral.key")
        with open(key_file, encoding="utf-8") as f:
            key = f.read().strip()
        allow = ",".join("".join(c for c in str(n) if c.isdigit()) for n in conf.get("allow", []))
        allow = ",".join(n for n in allow.split(",") if len(n) >= 6)

        settings = [("api_key", key), ("owner", conf["owner"]), ("place", conf["place"])]
        if a.ssid is not None:
            settings += [("wifi_ssid", a.ssid), ("wifi_pass", a.password or "")]
        if a.ssid2 is not None:
            settings += [("wifi_ssid2", a.ssid2), ("wifi_pass2", a.password2 or "")]
        if allow:
            settings.append(("allow", allow))

    ser = serial.Serial()
    ser.port, ser.baudrate, ser.timeout = a.port, 115200, 0.2
    ser.dtr = ser.rts = False
    ser.open()
    time.sleep(0.3)
    ser.reset_input_buffer()
    failed = 0
    for name, value in settings:
        ser.write(f"set {name} {quote(value)}\r".encode("utf-8"))
        deadline, buf, result = time.time() + 4, b"", "no answer"
        while time.time() < deadline and result == "no answer":
            buf += ser.read(256)
            if f"OK {name}".encode() in buf:
                result = "saved"
            elif b"ERR" in buf:
                result = "REFUSED"
        failed += result != "saved"
        print(f"  {name:10s} {result}")           # the board's echo (which holds the value) is never shown
    if not failed and not a.no_restart:
        ser.write(b"restart\r")
        print("  board restarting")
    ser.close()
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
