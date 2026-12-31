#!/usr/bin/env python3
"""Sprach-Client: Mikrofon -> Whisper -> Hermes-API -> Piper -> Lautsprecher."""

from __future__ import annotations

import argparse
import json
import os
import re
import struct
import subprocess
import sys
import time
import urllib.error
import urllib.request
from pathlib import Path

import numpy as np

BASE_DIR = Path(__file__).resolve().parent
DEFAULT_ENV_FILE = Path.home() / ".config" / "hermes-voice" / "env" / "env"
DEFAULT_URL = "http://192.168.178.56:8642"
DEFAULT_VOICE = BASE_DIR / "models" / "de_DE-thorsten-medium.onnx"
WHISPER_DIR = BASE_DIR / "models" / "whisper"

CAPTURE_RATE = 48000
CAPTURE_CHANNELS = 2
STT_RATE = 16000
FRAME_MS = 30
FRAME_BYTES = CAPTURE_RATE * FRAME_MS // 1000 * CAPTURE_CHANNELS * 2

VOICE_SYSTEM_PROMPT = (
    "Deine Antwort wird über einen Lautsprecher vorgelesen. Antworte auf Deutsch, "
    "kurz und in ganzen Sätzen, ohne Markdown, Listen, Code, Links oder Emojis."
)


class HermesError(RuntimeError):
    pass


def load_env_file(path: Path) -> dict[str, str]:
    values: dict[str, str] = {}
    if not path.is_file():
        return values
    for line in path.read_text(encoding="utf-8-sig").splitlines():
        line = line.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        name, _, value = line.partition("=")
        value = value.strip()
        if len(value) >= 2 and value[0] == value[-1] and value[0] in "'\"":
            value = value[1:-1]
        values[name.strip().removeprefix("export ").strip()] = value
    return values


def find_alsa_card(pattern: str, cards_text: str | None = None) -> int:
    """Kartennummer des ersten ALSA-Geräts, dessen Zeile `pattern` enthält."""
    if cards_text is None:
        cards_text = Path("/proc/asound/cards").read_text()
    for line in cards_text.splitlines():
        match = re.match(r"\s*(\d+)\s+\[", line)
        if match and pattern.lower() in line.lower():
            return int(match.group(1))
    raise RuntimeError(f"Kein ALSA-Gerät mit '{pattern}' gefunden. Ist das Board per USB verbunden?")


def to_mono16k(raw: bytes) -> np.ndarray:
    """48 kHz Stereo S16 -> 16 kHz Mono float32 (Kanäle gemittelt, je 3 Samples gemittelt)."""
    samples = np.frombuffer(raw[: len(raw) - len(raw) % 4], dtype="<i2").astype(np.float32)
    mono = samples.reshape(-1, CAPTURE_CHANNELS).mean(axis=1)
    mono = mono[: len(mono) - len(mono) % 3].reshape(-1, 3).mean(axis=1)
    return mono / 32768.0


def dbfs(value: float) -> float:
    return 20.0 * float(np.log10(max(value, 1e-9)))


def frame_rms(frame: np.ndarray) -> float:
    if frame.size == 0:
        return 0.0
    centered = frame - frame.mean()
    return float(np.sqrt(np.mean(centered * centered)))


def normalize(audio: np.ndarray, target_peak: float = 0.9, max_gain_db: float = 60.0) -> np.ndarray:
    """Hebt leise Aufnahmen an; das Mikrofon des Boards liefert sehr niedrige Pegel."""
    if audio.size == 0:
        return audio
    audio = audio - audio.mean()
    peak = float(np.percentile(np.abs(audio), 99.9))
    if peak <= 0.0:
        return audio
    gain = min(target_peak / peak, 10.0 ** (max_gain_db / 20.0))
    return np.clip(audio * gain, -1.0, 1.0).astype(np.float32)


class Endpointer:
    """Erkennt Anfang und Ende einer Äußerung anhand des Pegels je Frame.

    Die Schwelle richtet sich nach dem Grundrauschen der ersten Frames, weil
    das Mikrofon keinen festen, bekannten Pegel hat.
    """

    def __init__(
        self,
        frame_ms: int = FRAME_MS,
        calibrate_ms: int = 300,
        start_ms: int = 90,
        silence_ms: int = 900,
        max_ms: int = 20000,
        wait_ms: int = 8000,
        ratio: float = 3.0,
        min_threshold: float = 4.0 / 32768.0,
    ):
        self.calibrate_frames = max(1, calibrate_ms // frame_ms)
        self.start_frames = max(1, start_ms // frame_ms)
        self.silence_frames = max(1, silence_ms // frame_ms)
        self.max_frames = max_ms // frame_ms
        self.wait_frames = wait_ms // frame_ms
        self.ratio = ratio
        self.min_threshold = min_threshold
        self.noise: list[float] = []
        self.threshold = min_threshold
        self.frames = 0
        self.loud_run = 0
        self.quiet_run = 0
        self.started_at: int | None = None

    def feed(self, rms: float) -> str:
        """Liefert 'wait', 'speech', 'done' (Äußerung fertig) oder 'timeout' (nichts gehört)."""
        index = self.frames
        self.frames += 1
        if len(self.noise) < self.calibrate_frames:
            self.noise.append(rms)
            if len(self.noise) == self.calibrate_frames:
                self.threshold = max(float(np.median(self.noise)) * self.ratio, self.min_threshold)
            return "wait"
        loud = rms > self.threshold
        if self.started_at is None:
            self.loud_run = self.loud_run + 1 if loud else 0
            if self.loud_run >= self.start_frames:
                self.started_at = index - self.start_frames + 1
                return "speech"
            if index >= self.calibrate_frames + self.wait_frames:
                return "timeout"
            return "wait"
        self.quiet_run = 0 if loud else self.quiet_run + 1
        if self.quiet_run >= self.silence_frames or index - self.started_at >= self.max_frames:
            return "done"
        return "speech"


class RecordKey:
    event = struct.Struct("@llHHi")

    def __init__(self):
        self.triggered = False
        self.fd = None
        for node in Path("/sys/class/input").glob("event*"):
            ids = node / "device/id"
            if ((ids / "vendor").read_text().strip(), (ids / "product").read_text().strip()) != ("303a", "8000"):
                continue
            # KEY_RECORD = 167. Skip ALSA jack devices sharing the same USB IDs.
            bits = (node / "device/capabilities/key").read_text().split()
            if int("".join([bits[0]] + [b.zfill(struct.calcsize("L") * 2) for b in bits[1:]]), 16) & (1 << 167):
                self.fd = os.open("/dev/input/" + node.name, os.O_RDONLY | os.O_NONBLOCK)
                break

    def pressed(self) -> bool:
        if self.fd is None:
            return False
        try:
            events = os.read(self.fd, self.event.size * 16)
        except BlockingIOError:
            return False
        return any((kind, code, value) == (1, 167, 1)
                   for _, _, kind, code, value in self.event.iter_unpack(events))

    def close(self):
        if self.fd is not None:
            os.close(self.fd)


def record_utterance(card: int, endpointer: Endpointer | None = None,
                     key: RecordKey | None = None) -> np.ndarray | None:
    """Nimmt eine Äußerung auf. Liefert 16-kHz-Mono oder None, wenn niemand gesprochen hat."""
    endpointer = endpointer or Endpointer()
    command = [
        "arecord", "-q", "-D", f"hw:{card},0", "-f", "S16_LE",
        "-r", str(CAPTURE_RATE), "-c", str(CAPTURE_CHANNELS), "-t", "raw",
    ]
    process = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    frames: list[np.ndarray] = []
    state = "wait"
    try:
        while True:
            raw = process.stdout.read(FRAME_BYTES)
            if len(raw) < FRAME_BYTES:
                error = process.stderr.read().decode(errors="replace").strip()
                raise RuntimeError(f"Aufnahme abgebrochen: {error or 'arecord lieferte keine Daten'}")
            frame = to_mono16k(raw)
            if key is not None and key.pressed():
                key.triggered = True
                frames.clear()
                fresh = Endpointer()
                fresh.threshold = endpointer.threshold
                fresh.calibrate_frames = 0
                endpointer = fresh
            frames.append(frame)
            state = endpointer.feed(frame_rms(frame))
            if state in ("done", "timeout"):
                break
    finally:
        process.terminate()
        process.wait(timeout=5)
    if state == "timeout" or endpointer.started_at is None:
        return None
    lead_in = 10
    first = max(endpointer.calibrate_frames, endpointer.started_at - lead_in)
    return np.concatenate(frames[first:])


def mic_test(card: int, seconds: float = 5.0) -> dict[str, float]:
    command = [
        "arecord", "-q", "-D", f"hw:{card},0", "-f", "S16_LE", "-r", str(CAPTURE_RATE),
        "-c", str(CAPTURE_CHANNELS), "-t", "raw", "-d", str(int(np.ceil(seconds))),
    ]
    raw = subprocess.run(command, capture_output=True, check=True).stdout
    audio = to_mono16k(raw)
    frame = STT_RATE * FRAME_MS // 1000
    levels = np.array([frame_rms(audio[i : i + frame]) for i in range(0, len(audio) - frame, frame)])
    return {
        "leise_dbfs": dbfs(float(np.percentile(levels, 10))),
        "laut_dbfs": dbfs(float(np.percentile(levels, 95))),
        "spitze_dbfs": dbfs(float(np.abs(audio - audio.mean()).max())),
    }


_EMOJI = re.compile("[\U0001F000-\U0001FAFF\U00002600-\U000027BF\U0000FE0F\U0000200D]")


def clean_for_speech(text: str) -> str:
    """Entfernt Markdown, Code, Links und Emojis, damit Piper sie nicht vorliest."""
    text = re.sub(r"```.*?```", " ", text, flags=re.S)
    text = re.sub(r"`([^`]*)`", r"\1", text)
    text = re.sub(r"!?\[([^\]]*)\]\([^)]*\)", r"\1", text)
    text = re.sub(r"https?://\S+", " ", text)
    text = re.sub(r"^\s{0,3}#{1,6}\s*", "", text, flags=re.M)
    text = re.sub(r"^\s*(?:[-*+•]|\d+[.)])\s+", "", text, flags=re.M)
    text = re.sub(r"^\s*>\s?", "", text, flags=re.M)
    text = re.sub(r"(?<!\w)(\*\*|__|\*|_|~~)(?=\S)(.+?)(?<=\S)\1(?!\w)", r"\2", text)
    text = _EMOJI.sub("", text)
    text = re.sub(r"\s*\n+\s*", " ", text)
    return re.sub(r"\s{2,}", " ", text).strip()


class HermesClient:
    def __init__(self, url: str, api_key: str, model: str | None = None, timeout: float = 300.0):
        self.url = url.rstrip("/")
        self.api_key = api_key
        self.model = model
        self.timeout = timeout

    def _request(self, path: str, payload: dict | None = None, timeout: float | None = None) -> dict:
        data = None if payload is None else json.dumps(payload).encode()
        request = urllib.request.Request(self.url + path, data=data)
        request.add_header("Authorization", f"Bearer {self.api_key}")
        if data is not None:
            request.add_header("Content-Type", "application/json")
        try:
            with urllib.request.urlopen(request, timeout=timeout or self.timeout) as response:
                return json.load(response)
        except urllib.error.HTTPError as error:
            body = error.read().decode(errors="replace")
            try:
                detail = json.loads(body)["error"]["message"]
            except (ValueError, KeyError, TypeError):
                detail = body[:200]
            if error.code == 401:
                raise HermesError(
                    f"Hermes lehnt den Schlüssel ab ({detail}). HERMES_API_KEY muss dem "
                    "API_SERVER_KEY auf dem Hermes-Rechner entsprechen."
                ) from None
            raise HermesError(f"Hermes antwortet mit HTTP {error.code}: {detail}") from None
        except (urllib.error.URLError, TimeoutError, OSError) as error:
            raise HermesError(f"Hermes unter {self.url} nicht erreichbar: {error}") from None

    def models(self) -> list[str]:
        return [entry["id"] for entry in self._request("/v1/models", timeout=10).get("data", [])]

    def chat(self, messages: list[dict]) -> str:
        if not self.model:
            available = self.models()
            if not available:
                raise HermesError("Hermes meldet kein Modell unter /v1/models.")
            self.model = available[0]
        reply = self._request("/v1/chat/completions", {"model": self.model, "messages": messages})
        try:
            choice = reply["choices"][0]
            content = choice["message"]["content"] or ""
        except (KeyError, IndexError, TypeError):
            raise HermesError(f"Unerwartete Antwort von Hermes: {str(reply)[:200]}") from None
        if choice.get("finish_reason") in ("error", "cancelled"):
            raise HermesError(f"Hermes hat den Auftrag nicht abgeschlossen ({choice['finish_reason']}): {content[:200]}")
        return content


class Speaker:
    def __init__(self, card: int, voice_path: Path):
        from piper import PiperVoice

        if not voice_path.is_file():
            raise RuntimeError(f"Piper-Stimme fehlt: {voice_path}")
        self.card = card
        self.voice = PiperVoice.load(str(voice_path))
        self.rate = self.voice.config.sample_rate

    def say(self, text: str) -> None:
        text = clean_for_speech(text)
        if not text:
            return
        command = [
            "aplay", "-q", "-D", f"plughw:{self.card},0", "-f", "S16_LE",
            "-r", str(self.rate), "-c", "1", "-t", "raw",
        ]
        player = subprocess.Popen(command, stdin=subprocess.PIPE, stderr=subprocess.PIPE)
        try:
            for chunk in self.voice.synthesize(text):
                player.stdin.write(chunk.audio_int16_bytes)
            player.stdin.close()
            if player.wait() != 0:
                raise RuntimeError(f"Wiedergabe fehlgeschlagen: {player.stderr.read().decode(errors='replace').strip()}")
        except BrokenPipeError:
            error = player.stderr.read().decode(errors="replace").strip()
            raise RuntimeError(f"Wiedergabe fehlgeschlagen: {error}") from None
        finally:
            if player.poll() is None:
                player.kill()


class Transcriber:
    def __init__(self, model_name: str, language: str = "de"):
        from faster_whisper import WhisperModel

        self.language = language
        self.model = WhisperModel(model_name, device="cpu", compute_type="int8", download_root=str(WHISPER_DIR))

    def transcribe(self, audio: np.ndarray) -> str:
        segments, _ = self.model.transcribe(
            normalize(audio), language=self.language, beam_size=1,
            vad_filter=True, condition_on_previous_text=False,
        )
        return " ".join(segment.text.strip() for segment in segments).strip()


def trim_history(messages: list[dict], max_messages: int = 20) -> list[dict]:
    """Behält die Systemnachricht und die letzten Nachrichten, beginnend mit einer Nutzerfrage."""
    system, rest = messages[:1], messages[1:]
    rest = rest[-max_messages:]
    while rest and rest[0]["role"] != "user":
        rest = rest[1:]
    return system + rest


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--url", default=os.environ.get("HERMES_URL", DEFAULT_URL), help="Adresse der Hermes-API")
    parser.add_argument("--model", default=os.environ.get("HERMES_MODEL"), help="Modellname, sonst der erste aus /v1/models")
    parser.add_argument("--env-file", type=Path, default=DEFAULT_ENV_FILE, help="Datei mit HERMES_API_KEY=...")
    parser.add_argument("--device", default="ESP UAC", help="Namensteil des ALSA-Geräts")
    parser.add_argument("--whisper", default="base", help="Whisper-Modell (tiny, base, small)")
    parser.add_argument("--voice", type=Path, default=DEFAULT_VOICE, help="Piper-Stimme (.onnx)")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--wake-word", action="store_true",
                      help='Lokal auf „Hermes, <Frage>“ oder „Hermes“ mit anschließender Frage warten')
    mode.add_argument("--continuous", action="store_true", help="dauernd zuhören statt auf Enter zu warten")
    mode.add_argument("--mic-test", action="store_true", help="5 s Mikrofonpegel messen und beenden")
    mode.add_argument("--say", metavar="TEXT", help="Text vorlesen und beenden")
    mode.add_argument("--listen-once", action="store_true", help="eine Äußerung erkennen, Text ausgeben und beenden")
    mode.add_argument("--ask", metavar="TEXT", help="Text an Hermes schicken, Antwort vorlesen und beenden")
    return parser


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    card = find_alsa_card(args.device)

    if args.mic_test:
        print("Messe 5 Sekunden, bitte normal sprechen ...", flush=True)
        result = mic_test(card)
        print(f"Ruhe {result['leise_dbfs']:.1f} dBFS | laut {result['laut_dbfs']:.1f} dBFS | Spitze {result['spitze_dbfs']:.1f} dBFS")
        print(f"Abstand Sprache zu Ruhe: {result['laut_dbfs'] - result['leise_dbfs']:.1f} dB")
        return 0

    if args.say is not None:
        Speaker(card, args.voice).say(args.say)
        return 0

    if args.listen_once:
        transcriber = Transcriber(args.whisper)
        print("Bitte sprechen ...", flush=True)
        audio = record_utterance(card)
        print(transcriber.transcribe(audio) if audio is not None else "(nichts gehört)")
        return 0

    api_key = os.environ.get("HERMES_API_KEY") or load_env_file(args.env_file).get("HERMES_API_KEY")
    if not api_key:
        print(f"HERMES_API_KEY fehlt (Umgebung oder {args.env_file}).", file=sys.stderr)
        return 2
    hermes = HermesClient(args.url, api_key, args.model)
    messages = [{"role": "system", "content": VOICE_SYSTEM_PROMPT}]

    try:
        if args.ask is not None:
            messages.append({"role": "user", "content": args.ask})
            answer = hermes.chat(messages)
            print(f"Hermes: {answer}")
            Speaker(card, args.voice).say(answer)
            return 0

        print(f"Verbunden mit Hermes, Modelle: {', '.join(hermes.models()) or 'keine'}")
    except HermesError as error:
        print(error, file=sys.stderr)
        return 1

    speaker = Speaker(card, args.voice)
    transcriber = Transcriber(args.whisper)
    print("Bereit. Strg+C beendet.")
    awaiting_question = False
    try:
        while True:
            if not (args.continuous or args.wake_word):
                input("Enter drücken, dann sprechen ... ")
            print("Ich höre zu ...", flush=True)
            key = RecordKey() if args.wake_word else None
            try:
                audio = record_utterance(card, key=key)
            finally:
                if key is not None:
                    key.close()
            if audio is None:
                awaiting_question = False
                if not (args.continuous or args.wake_word):
                    print("Nichts gehört.")
                continue
            started = time.monotonic()
            text = transcriber.transcribe(audio)
            if not text:
                awaiting_question = False
                continue
            if args.wake_word and not awaiting_question and not (key and key.triggered):
                match = re.match(r"^\s*hermes\b[\s,.:;!?–—-]*(.*)$", text, re.I | re.S)
                if not match:
                    continue
                text = match[1].strip()
                if not text:
                    speaker.say("Ja?")
                    awaiting_question = True
                    continue
            awaiting_question = False
            print(f"Du: {text}  ({time.monotonic() - started:.1f} s)")
            messages.append({"role": "user", "content": text})
            try:
                answer = hermes.chat(messages)
            except HermesError as error:
                messages.pop()
                print(error, file=sys.stderr)
                speaker.say("Hermes ist gerade nicht erreichbar.")
                continue
            messages.append({"role": "assistant", "content": answer})
            messages = trim_history(messages)
            print(f"Hermes: {answer}")
            speaker.say(answer)
    except (KeyboardInterrupt, EOFError):
        print()
    return 0


if __name__ == "__main__":
    sys.exit(main())
