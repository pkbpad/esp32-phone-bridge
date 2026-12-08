"""
Self-test of the AI half, no phone needed:
  Piper speaks a question -> Voxtral transcribes it -> DeepSeek answers -> Piper speaks the answer.
Writes out/selftest_*.wav and prints the timings. Run from the project folder:
  python tools/selftest.py
"""
import os
import sys
import wave

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
from bephone.ai import AI, Voice, load_conf, resample, split_tags, timed  # noqa: E402

QUESTIONS = {
    "en": "Hello, is Ravi available? I wanted to ask about the meeting tomorrow.",
    "kn": "ನಮಸ್ಕಾರ, ಇವತ್ತು ಮಳೆ ಬರುತ್ತಾ?",
}


def save(path, audio, sr):
    with wave.open(path, "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(sr)
        w.writeframes((np.clip(audio, -1, 1) * 32767).astype(np.int16).tobytes())


def main():
    conf = load_conf()
    ai, (voice, load_s) = AI(conf), timed(Voice, conf)
    print(f"voices loaded in {load_s:.1f} s")
    out = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "out")
    os.makedirs(out, exist_ok=True)
    for lang, q in QUESTIONS.items():
        (audio, sr), _ = timed(voice.say, q)
        pcm16k = (resample(audio, sr, 16000) * 32767).astype(np.int16)
        text, stt_s = timed(ai.transcribe, pcm16k)
        (reply, model), chat_s = timed(ai.chat, ai.system(screening=(lang == "en")),
                                       [{"role": "user", "content": text}])
        spoken, tags = split_tags(reply)
        (ans, asr), tts_s = timed(voice.say, spoken)
        save(os.path.join(out, f"selftest_{lang}.wav"), ans, asr)
        print(f"\n[{lang}] heard ({stt_s:.2f} s): {text}\n     reply ({model}, {chat_s:.2f} s): {spoken}"
              f"\n     tags: {tags}  voice: {len(ans) / asr:.1f} s audio in {tts_s:.2f} s")


if __name__ == "__main__":
    main()
