"""
The AI half of bephone: speech-to-text, the reply, and the voice.

Ported from an earlier phone-based call assistant, same models and voices:
  - speech-to-text: Mistral voxtral-mini-transcribe-3 (Kannada comes back in Kannada script;
    a Devanagari result is transcribed again with language=kn)
  - reply: deepseek-v4-1-flash-1017 via Mistral's API, fallback mistral-small-latest
  - voice: Piper, English en_GB-jenny_dioco-medium, Kannada kn_IN-google-medium speaker knf_09696

The Mistral key is read from the file named by MISTRAL_KEY_FILE, or "key_file" in config.json, or
~/.mistral.key; it is never copied into this project.
"""
import datetime as dt
import io
import json
import os
import re
import time
import urllib.request
import uuid
import wave

import numpy as np

API = "https://api.mistral.ai/v1"
HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

DEFAULTS = {
    "owner": "the owner",
    "place": "India",
    "stt_model": "voxtral-mini-transcribe-3",
    "chat_model": "deepseek-v4-1-flash-1017",
    "fallback_model": "mistral-small-latest",
    # Piper voice per reply language: [model file in voices/, speaker id or null]
    "voices": {"en": ["en_GB-jenny_dioco-medium", None], "kn": ["kn_IN-google-medium", 0]},
    "greeting": "Hello, I am an AI assistant. How can I help you? ನೀವು ಕನ್ನಡದಲ್ಲೂ ಮಾತನಾಡಬಹುದು.",
    "screen_greeting": "Hello, this is {owner}'s AI assistant. {owner} cannot take your call right "
                       "now. May I know who is calling, and what it is about? ನೀವು ಕನ್ನಡದಲ್ಲೂ ಮಾತನಾಡಬಹುದು.",
    "goodbye": "Thank you for calling. Goodbye!",
    "goodbye_kn": "ಕರೆ ಮಾಡಿದ್ದಕ್ಕೆ ಧನ್ಯವಾದಗಳು. ನಮಸ್ಕಾರ!",
}
NOT_SUPPORTED = ("Sorry, I can only understand English and Kannada. "
                 "ಕ್ಷಮಿಸಿ, ನನಗೆ ಇಂಗ್ಲಿಷ್ ಮತ್ತು ಕನ್ನಡ ಮಾತ್ರ ಅರ್ಥವಾಗುತ್ತದೆ.")


def key_file(conf):
    """Where the Mistral key is: MISTRAL_KEY_FILE, else "key_file" in config.json, else ~/.mistral.key."""
    return os.environ.get("MISTRAL_KEY_FILE") or conf.get("key_file") or         os.path.join(os.path.expanduser("~"), ".mistral.key")

def load_conf(path=None):
    conf = dict(DEFAULTS)
    path = path or os.path.join(HERE, "config.json")
    if os.path.exists(path):
        with open(path, encoding="utf-8") as f:
            conf.update(json.load(f))
    with open(key_file(conf), encoding="utf-8") as f:
        conf["key"] = f.read().strip()
    return conf


def script_lang(text):
    """'kn' if the text is mostly Kannada script, 'deva' for Devanagari, else 'en'."""
    kn = sum(1 for c in text if "\u0C80" <= c <= "\u0CFF")
    dv = sum(1 for c in text if "\u0900" <= c <= "\u097F")
    letters = sum(1 for c in text if c.isalpha()) or 1
    if kn / letters > 0.3:
        return "kn"
    if dv / letters > 0.3:
        return "deva"
    return "en"


def split_tags(reply):
    """Removes [[...]] tags (name, done, remember...) and returns (spoken text, {tag: value})."""
    tags = {}
    for m in re.finditer(r"\[\[(\w+)(?::\s*(.*?))?\]\]", reply):
        tags[m.group(1).lower()] = (m.group(2) or "").strip()
    return re.sub(r"\[\[.*?\]\]", "", reply).strip(), tags


class AI:
    def __init__(self, conf):
        self.c = conf

    def _req(self, path, data, ctype, timeout=30):
        req = urllib.request.Request(API + path, data=data, headers={
            "Authorization": "Bearer " + self.c["key"], "Content-Type": ctype})
        return json.load(urllib.request.urlopen(req, timeout=timeout))

    # ------------------------------------------------------------ speech to text
    def stt(self, pcm16k, language=None):
        """pcm16k: int16 numpy array, mono 16 kHz. Returns the text."""
        buf = io.BytesIO()
        with wave.open(buf, "wb") as w:
            w.setnchannels(1)
            w.setsampwidth(2)
            w.setframerate(16000)
            w.writeframes(pcm16k.astype(np.int16).tobytes())
        b = uuid.uuid4().hex
        parts = [f'--{b}\r\nContent-Disposition: form-data; name="model"\r\n\r\n{self.c["stt_model"]}\r\n'.encode()]
        if language:
            parts.append(f'--{b}\r\nContent-Disposition: form-data; name="language"\r\n\r\n{language}\r\n'.encode())
        parts += [f'--{b}\r\nContent-Disposition: form-data; name="file"; filename="a.wav"\r\n'
                  f'Content-Type: audio/wav\r\n\r\n'.encode(), buf.getvalue(), f"\r\n--{b}--\r\n".encode()]
        d = self._req("/audio/transcriptions", b"".join(parts), f"multipart/form-data; boundary={b}")
        return d.get("text", "").strip()

    def transcribe(self, pcm16k):
        """Speech to text with the Kannada fix: a Devanagari result is retried with language=kn."""
        text = self.stt(pcm16k)
        if text and script_lang(text) == "deva":
            kn = self.stt(pcm16k, language="kn")
            if script_lang(kn) == "kn":
                return kn
        return text

    # ------------------------------------------------------------ the reply
    def system(self, screening=False):
        now = dt.datetime.now()
        owner = self.c["owner"]
        common = ("You are speaking on a phone call, so answer in one to three short spoken sentences. "
                  "No markdown, lists, emojis, URLs or special symbols; say numbers the way people speak "
                  "them. You understand and speak English and Kannada only. Reply in the language of the "
                  "caller's last message: if it is in Kannada, reply only in Kannada written in Kannada "
                  "script, with numbers and times as Kannada words; if it is in English, reply in English. "
                  f"If the caller uses any other language, reply exactly: \"{NOT_SUPPORTED}\" "
                  "The caller's words come from speech recognition and may be garbled: work out the most "
                  "likely meaning; only ask them to repeat if you truly cannot guess. "
                  "When the caller tells you their name, add [[name: their name]] at the very end. ")
        if screening:
            return (f"You are {owner}'s AI assistant answering a call from a number you do not know. "
                    f"{owner} cannot take the call. Your only job is to find out politely who is calling "
                    "and what the call is about, one short question at a time. Do not answer general "
                    f"questions and never share anything about {owner}. As soon as you know their name and "
                    f"the reason, or they decline to say, thank them, say you will pass the message to "
                    f"{owner}, say goodbye, and add [[done]] at the very end. " + common +
                    f"Current local time: {now.strftime('%A %d %B %Y, %I:%M %p')} (IST).")
        return (f"You are a friendly AI voice assistant answering {owner}'s phone in {self.c['place']}. "
                + common + "You cannot look anything up during the call. "
                f"Current local time: {now.strftime('%A %d %B %Y, %I:%M %p')} (IST).")

    def chat(self, system, history, max_tokens=400, temperature=0.5):
        msgs = [{"role": "system", "content": system}] + history[-16:]
        for model in (self.c["chat_model"], self.c["fallback_model"]):
            try:
                d = self._req("/chat/completions", json.dumps(
                    {"model": model, "messages": msgs, "max_tokens": max_tokens,
                     "temperature": temperature}).encode(), "application/json")
                text = d["choices"][0]["message"]["content"] or ""
                if isinstance(text, list):      # some models return content parts
                    text = "".join(p.get("text", "") for p in text if p.get("type") == "text")
                text = re.sub(r"<think>.*?</think>", "", text, flags=re.S).strip()
                if text:
                    return text, model
            except Exception as e:  # noqa: BLE001
                print(f"chat {model} failed: {e}")
        return "Sorry, I could not reach the AI service just now.", "none"


class Voice:
    """Piper voices, loaded once. say(text) -> (float32 audio, sample rate), voice picked by script."""

    def __init__(self, conf):
        import warnings
        warnings.filterwarnings("ignore", category=DeprecationWarning)
        from piper import PiperVoice, SynthesisConfig
        self._cfg = SynthesisConfig
        self.voices = {}
        for lang, (name, speaker) in conf["voices"].items():
            v = PiperVoice.load(os.path.join(HERE, "voices", name + ".onnx"))
            self.voices[lang] = (v, speaker)

    def say(self, text, speed=1.0):
        lang = "kn" if script_lang(text) == "kn" else "en"
        v, speaker = self.voices[lang]
        cfg = self._cfg(speaker_id=speaker, length_scale=1.0 / max(0.5, speed))
        chunks = [c.audio_float_array for c in v.synthesize(text, cfg)]
        audio = np.concatenate(chunks) if chunks else np.zeros(0, np.float32)
        return audio.astype(np.float32), v.config.sample_rate


def resample(audio, src, dst):
    """Linear resampling (good enough for speech)."""
    if src == dst or len(audio) == 0:
        return audio
    n = int(len(audio) * dst / src)
    x = np.linspace(0, len(audio) - 1, n)
    return np.interp(x, np.arange(len(audio)), audio).astype(np.float32)


def timed(fn, *a, **k):
    t0 = time.time()
    r = fn(*a, **k)
    return r, time.time() - t0
