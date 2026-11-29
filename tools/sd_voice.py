#!/usr/bin/env python3
"""Voice helpers for the SUPER DESKTOP ESP32 client, run by a harness.

  sd-transcribe FILE.wav
      Prints the detected language and the text, using local Whisper on the GPU.

  sd-speak --to HOST:PORT --key KEY --lang LANG "text"
      Speaks the text with a local Piper voice and plays it on the device.

Installed into ~/.local/share/sd-voice by tools/install_voice.sh.
"""
import argparse
import os
import subprocess
import sys
import tempfile
import urllib.request
import wave

HOME = os.path.expanduser("~/.local/share/sd-voice")
VOICES = os.path.join(HOME, "voices")
WHISPER_MODEL = os.environ.get("SD_WHISPER_MODEL", "large-v3-turbo")
# Speech is always taken as Ukrainian: detection on short clips keeps
# mistaking it for Russian or Polish. SD_WHISPER_LANG=auto detects instead.
WHISPER_LANG = os.environ.get("SD_WHISPER_LANG", "uk")

# One Piper voice per language; anything else falls back to English.
PIPER_VOICES = {
    "uk": "uk_UA-ukrainian_tts-medium",
    "en": "en_US-lessac-medium",
    "ru": "ru_RU-irina-medium",
    "pl": "pl_PL-gosia-medium",
    "de": "de_DE-thorsten-medium",
    "fr": "fr_FR-siwis-medium",
    "es": "es_ES-davefx-medium",
    "it": "it_IT-paola-medium",
    "cs": "cs_CZ-jirka-medium",
}


def transcribe(args):
    from faster_whisper import WhisperModel

    try:
        model = WhisperModel(WHISPER_MODEL, device="cuda", compute_type="float16")
    except Exception as error:  # no usable GPU: slower, still works
        print(f"(GPU unavailable: {error}; using CPU)", file=sys.stderr)
        model = WhisperModel(WHISPER_MODEL, device="cpu", compute_type="int8")
    # Decode with ffmpeg rather than faster-whisper's PyAV path, which breaks
    # whenever PyAV changes its API.
    import numpy

    pcm = subprocess.run(
        ["ffmpeg", "-loglevel", "error", "-i", args.file, "-f", "f32le", "-ac", "1", "-ar", "16000", "-"],
        check=True,
        capture_output=True,
    ).stdout
    audio = numpy.frombuffer(pcm, dtype=numpy.float32)
    language = None if WHISPER_LANG == "auto" else WHISPER_LANG
    segments, info = model.transcribe(audio, language=language, beam_size=5, vad_filter=True)
    text = " ".join(segment.text.strip() for segment in segments).strip()
    print(f"language: {info.language}")
    print(f"text: {text or '(nothing heard)'}")


def voice_model(lang):
    name = PIPER_VOICES.get(lang.split("-")[0].lower(), PIPER_VOICES["en"])
    path = os.path.join(VOICES, name + ".onnx")
    if not os.path.exists(path):
        os.makedirs(VOICES, exist_ok=True)
        subprocess.run(
            [sys.executable, "-m", "piper.download_voices", "--download-dir", VOICES, name],
            check=True,
            stdout=subprocess.DEVNULL,
        )
    return path


def speak(args):
    from piper import PiperVoice

    text = " ".join(args.text).strip()
    if not text:
        sys.exit("nothing to say")
    if args.lang.split("-")[0].lower() == "uk":
        # The Ukrainian voice's symbol table only has lowercase letters.
        text = text.lower()
    voice = PiperVoice.load(voice_model(args.lang))
    with tempfile.TemporaryDirectory() as tmp:
        raw = os.path.join(tmp, "raw.wav")
        out = os.path.join(tmp, "out.wav")
        with wave.open(raw, "wb") as wav:
            voice.synthesize_wav(text, wav)
        # The device plays 16 kHz mono 16-bit PCM only.
        subprocess.run(
            ["ffmpeg", "-loglevel", "error", "-y", "-i", raw,
             "-ar", "16000", "-ac", "1", "-c:a", "pcm_s16le", out],
            check=True,
        )
        data = open(out, "rb").read()
    request = urllib.request.Request(
        f"http://{args.to}/speak",
        data=data,
        method="POST",
        headers={"Content-Type": "audio/wav", "X-SD-Key": args.key},
    )
    with urllib.request.urlopen(request, timeout=30) as response:
        print(f"played on the device ({response.status}, {len(data) // 32000} s)")


def main():
    name = sys.argv.pop(1) if len(sys.argv) > 1 else ""
    parser = argparse.ArgumentParser(prog=name)
    if name == "sd-transcribe":
        parser.add_argument("file")
        transcribe(parser.parse_args())
    elif name == "sd-speak":
        parser.add_argument("--to", required=True, help="device HOST:PORT")
        parser.add_argument("--key", required=True, help="reply key from the voice prompt")
        parser.add_argument("--lang", default="en", help="language code from sd-transcribe")
        parser.add_argument("text", nargs="+")
        speak(parser.parse_args())
    else:
        sys.exit("run as sd-transcribe or sd-speak")


if __name__ == "__main__":
    main()
