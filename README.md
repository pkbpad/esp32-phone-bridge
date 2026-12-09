# esp32-phone-bridge

An ESP32 that answers your Android phone's calls and lets an AI talk to the caller.

The board pairs with the phone as an ordinary Bluetooth hands-free device, like a car kit. When a call
comes in, it picks up and runs the whole conversation itself over Wi-Fi:

- **hearing:** Mistral's Voxtral speech-to-text;
- **replies:** a chat model;
- **voice:** Mistral's text-to-speech, decoded on the board.

Callers it doesn't know are screened ("who is calling, and what is it about?"). After the call it
posts a summary and the full transcript to your Telegram chat. It speaks English and Kannada.

No computer, app or root access is needed on the phone: only Bluetooth pairing.

![How a call flows through the phone, the ESP32, Mistral and Telegram](docs/flow.svg)

## What you need

| Part | Notes |
|---|---|
| An **original ESP32** (ESP32-D0WD, e.g. ESP32-DevKitC, WROOM-32 or WROVER) | Bluetooth Classic is required for call audio. ESP32-S3, C3 and C6 have Bluetooth LE only and **cannot** carry calls. 4 MB flash is enough; no PSRAM needed. |
| An Android phone | Any phone that supports a Bluetooth hands-free device (they all do). |
| 2.4 GHz Wi-Fi | During a call the radio is shared with Bluetooth, so only ~100–200 kbit/s gets through. That is enough. |
| A Mistral API key | Used for speech-to-text, the replies and the voices. |
| A Telegram bot (optional) | For the call reports: create one with @BotFather and get your chat ID. |

## How a call goes

1. **The phone rings.** The board gets the ring and the caller's number over Bluetooth. It opens the
   HTTPS connection to Mistral while the phone is still ringing.
2. **It answers after 2 rings** (about 6 s, setting `rings`). Numbers on the allow list get the full
   assistant; everyone else is screened.
3. **Greeting:** in English, with a line in Kannada saying the caller may speak Kannada too.
4. **Listening:** an energy-based voice detector with 0.3 s of pre-roll. The caller's speech is
   uploaded *while they speak*: 8 kHz mu-law WAV in a chunked HTTP request. A sentence ends after
   0.8 s of quiet (30 s at most).
5. **Speech to text:** `voxtral-mini-transcribe`. If Kannada comes back in Devanagari letters, the
   assistant asks the caller to repeat and tells the recogniser to expect Kannada for the rest of the
   call.
6. **The reply:** `deepseek-v4-1-flash` through Mistral's API, with `mistral-small-latest` as the fallback.
   It is one to three spoken sentences in the caller's language.
7. **The voice:** Mistral's TTS streams MP3 at about 70 kbit/s. The board decodes it with the Helix
   fixed-point decoder, built mono-only to save memory. The audio is resampled to the call's 16 kHz
   (or 8 kHz) and played as it arrives: the first sound comes about 0.5 s after the request.
8. **The end:** the board hangs up when the caller says goodbye, after 2 minutes of silence, or at
   the time limit (3 min for screening, 15 min otherwise). It then asks for a JSON summary (name,
   reason) and posts the summary and the transcript to Telegram.

If you answer the call yourself on the phone, the board hands the call audio back to the phone.

### Why it is built this way

The board has about 60 KB of free memory, so nothing is ever held whole: both directions stream.

| What | Memory |
|---|---|
| TLS record buffer | 16.8 KB, reserved at start-up |
| A TLS handshake | ~21 KB more |
| The MP3 decoder | ~23 KB, held only while a sentence is spoken |

The call transcript is kept in the chip's RTC memory, which is outside the heap. More details are in the
comments of [`firmware/bephone/main/assistant.c`](firmware/bephone/main/assistant.c) and
[`net.c`](firmware/bephone/main/net.c).

## Setting it up

### 1. Build and flash

The firmware is an ESP-IDF 5.5 project built with [PlatformIO](https://platformio.org/) (pioarduino
platform):

```sh
pio run -d firmware/bephone -t upload
```

Set your serial port in `firmware/bephone/platformio.ini` first (`upload_port`, `monitor_port`).
If you change `sdkconfig.defaults`, delete `firmware/bephone/sdkconfig.esp32dev` so it is regenerated.

### 2. Pair the phone

On first start the board is visible as **bephone**. Pair it from the phone's Bluetooth settings and
allow it to use calls. From then on it reconnects by itself. The `pair` console command makes it
visible again.

### 3. Put your settings on the board

Settings live in the board's flash (NVS), never in the source. Copy `config.example.json` to
`config.json`, which is ignored by git, and fill in your name, place and allow list. Put your Mistral
key in a file (default `~/.mistral.key`, or set `key_file` in `config.json`), then run:

```sh
pip install pyserial
python tools/provision.py --port COM13 --ssid "YourWiFi" --password "YourWiFiPassword"
```

A second network is optional (add `--ssid2 "OtherWiFi" --password2 "..."`). The board tries the
first network; after three failed attempts in a row it switches to the other one, back and forth until
one connects.

For Telegram reports, set the two environment variables and send only those:

```sh
TELEGRAM_BOT_TOKEN=... TELEGRAM_CHAT_ID=... python tools/provision.py --telegram
```

### 4. Turn on auto-answer

Open the serial console at 115200 baud (`python tools/board.py` shows the board's log and lets you
send commands). Then run:

```
set autoanswer 1
```

Use `set autoanswer 0` and `restart` to stop it, or `auto on|off` to change it only until the next restart.

## Console commands

| Command | What it does |
|---|---|
| `status` | Wi-Fi, phone link, auto-answer, Telegram, clock, free memory |
| `show` | All settings (secrets hidden) |
| `set <name> <value>` | Change and save a setting, e.g. `set rings 3`, `set voice_en voice_590` |
| `auto on\|off` | Auto-answer until the next restart |
| `selftest` | Voice → hearing → reply → voice over Wi-Fi, without a call |
| `tgtest [lines]` | Posts a made-up call report to Telegram |
| `pair` | Visible for Bluetooth pairing again |
| `restart` | Restarts the board |

### Settings

| Name | Default | Meaning |
|---|---|---|
| `owner`, `place` | "the owner", "India" | Used in the greeting and the prompt |
| `allow` | empty | Comma-separated numbers (last 10 digits) that get the full assistant |
| `rings` | 2 | Rings before answering (the phone signals one about every 5 s) |
| `autoanswer` | 0 | 1 = answer calls by itself after every start |
| `voice_en`, `voice_kn` | `voice_590`, `voice_3139` | Mistral voice IDs for English and Kannada |
| `stt_model`, `chat_model`, `chat_fb`, `tts_model` | see `cfg.c` | Mistral models |
| `tg_token`, `tg_chat` | empty | Telegram bot token and chat ID (secret) |
| `tg_number` | 0 | 1 = the report shows the caller's whole number, 0 = only its last 4 digits |
| `wifi_ssid`, `wifi_pass`, `api_key` | empty | Wi-Fi and the Mistral key (secret) |
| `wifi_ssid2`, `wifi_pass2` | empty | A second Wi-Fi network, used when the first can't be reached |

## Repository layout

| Path | What |
|---|---|
| `firmware/bephone/` | The assistant firmware: `main/assistant.c` (calls, listening, voice, reports), `net.c` (Wi-Fi and a small streaming HTTPS client), `bt_app_hf.c` (Bluetooth hands-free events), `cfg.c` (settings) |
| `firmware/bephone/components/helix_mp3/` | Helix MP3 decoder, from [chmorgan/libhelix-mp3](https://github.com/chmorgan/libhelix-mp3), built mono-only |
| `firmware/hfp_hf/` | The first test firmware: Espressif's hands-free example, trimmed, which echoes call audio back |
| `tools/board.py` | Serial console and log viewer; hides phone numbers and secrets |
| `tools/provision.py` | Puts settings and secrets onto the board over serial |
| `tools/hf_monitor.py` | Monitor for the `hfp_hf` test firmware |
| `bephone/ai.py`, `tools/selftest.py` | An earlier laptop-side version of the same pipeline, with local Piper voices. It is useful for trying the APIs from a PC; its voice models are not included (see below) |

## Not done yet

- **Barge-in:** the assistant doesn't hear the caller while it is speaking.
- **Memory across calls and web search.**
- **Bigger buffers:** some caller audio can be lost when Wi-Fi stalls; the receive buffer holds 1 s.
  A board with PSRAM, such as an ESP32-WROVER, would have room for much bigger buffers.

## Licences

The Helix MP3 decoder is under the RealNetworks RPSL/RCSL (see the licence files in its folder). The
`hfp_hf` example and the Bluetooth start-up code come from Espressif under Unlicense / CC0. The
optional Piper voices for the laptop version (`en_GB-jenny_dioco-medium`, `kn_IN-google-medium`) come
from [rhasspy/piper-voices](https://huggingface.co/rhasspy/piper-voices); download them into `voices/`.
