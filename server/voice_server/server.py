"""Hestia – voice assistant server.

Processing pipeline for one command from a satellite (ESP32):

    START, audio..., END  ->  Whisper (STT)  ->  intent router (LLM, JSON)
        ├─ command  ->  MQTT (Node-RED)  +  short spoken confirmation
        └─ chat     ->  LLM (streaming)  ->  Piper (per sentence)  ->  satellite

WebSocket protocol (text):
    satellite -> server:  START, END             (+ binary frames with 16 kHz audio)
    server -> satellite:  PLAY_START <rate>, PLAY_END, DONE, EMPTY, ERROR <reason>
                                                 (+ binary frames with speech)
"""

import array
import asyncio
import csv
import io
import json
import logging
import os
import re
import sys
import time
import wave
from datetime import datetime

import aiomqtt
import httpx
from websockets.asyncio.server import serve
from websockets.exceptions import ConnectionClosed

# ============================================================================
#  Configuration
#
#  Every value can be overridden with an environment variable (docker-compose
#  sets them). The defaults below work when the server runs directly on the
#  host, outside Docker.
# ============================================================================
def env(name, default):
    return os.environ.get(name, default)


HOST = env("HESTIA_HOST", "0.0.0.0")
PORT = int(env("HESTIA_PORT", "8765"))
SAMPLE_RATE = 16000                     # Hz, audio from the satellite microphones

WHISPER_URL = env("WHISPER_URL", "http://127.0.0.1:3330/inference")
LLM_URL = env("LLM_URL", "http://127.0.0.1:3331/v1/chat/completions")
TTS_URL = env("TTS_URL", "http://127.0.0.1:3332/synthesize")

LLM_SMALL_MODEL = env("LLM_INTENT_MODEL", "Qwen3.5-9B-UD-Q3_K_XL")     # intent router
CHAT_MODEL = env("LLM_CHAT_MODEL", "Qwen3.5-9B-UD-Q3_K_XL")            # chat
ASSISTANT_NAME = env("ASSISTANT_NAME", "Hestia")

MQTT_HOST = env("MQTT_HOST", "127.0.0.1")
MQTT_PORT = int(env("MQTT_PORT", "3334"))
MQTT_INTENT_TOPIC = env("MQTT_INTENT_TOPIC", "hestia/intent")         # Node-RED listens here

METRICS_FILE = env("METRICS_FILE", "metrics.csv")

TTS_LENGTH_SCALE = float(env("TTS_LENGTH_SCALE", "0.8"))   # Piper speaking rate (<1 = faster)
TTS_CHUNK = 2048                        # audio bytes per WS frame
TTS_PREBUFFER_S = 0.5                   # seconds of speech sent ahead at the start

# Commands recognised by the router. What actually happens is decided by Node-RED.
#   desc     – description for the model
#   say      – what Hestia says after sending the command
#   say_arg  – variant with the argument (e.g. channel number), if one was given
COMMANDS = {
    "light_on": {
        "desc": "włącz światło",
        "say": "Włączam światło.",
    },
    "light_off": {
        "desc": "wyłącz światło",
        "say": "Wyłączam światło.",
    },
    "change_channel": {
        "desc": "przełącz kanał w telewizorze (argument: numer kanału, jeśli podany)",
        "say": "Przełączam kanał.",
        "say_arg": "Przełączam na kanał {argument}.",
    },
}

# ============================================================================
#  Logging
# ============================================================================
logging.basicConfig(
    level=logging.INFO,
    format="%(asctime)s.%(msecs)03d %(levelname)-5s %(message)s",
    datefmt="%H:%M:%S",
)
logging.getLogger("httpx").setLevel(logging.WARNING)
logging.getLogger("websockets").setLevel(logging.WARNING)

log = logging.getLogger("hestia")

# ============================================================================
#  Prompts
# ============================================================================
COMMAND_LIST = "\n".join(f"- {cid}: {c['desc']}" for cid, c in COMMANDS.items())

INTENT_SCHEMA = {
    "type": "object",
    "properties": {
        "type":     {"enum": ["command", "chat"]},
        "command":  {"enum": list(COMMANDS) + ["none"]},
        "argument": {"type": ["string", "null"]},
    },
    "required": ["type", "command", "argument"],
}

INTENT_PROMPT = f"""Jesteś klasyfikatorem poleceń asystenta głosowego.
Dostajesz transkrypcję wypowiedzi użytkownika (po polsku, może zawierać błędy rozpoznawania mowy).

Jeśli wypowiedź to jedno z poniższych poleceń, zwróć type="command" i id polecenia:
{COMMAND_LIST}

W każdym innym przypadku (pytanie, rozmowa, prośba spoza listy) zwróć type="chat", command="none".
Pole argument wypełnij tylko, jeśli polecenie go wymaga i użytkownik go podał; w przeciwnym razie null.

Przykłady:
"zapal światło" -> {{"type": "command", "command": "light_on", "argument": null}}
"przełącz na dwójkę" -> {{"type": "command", "command": "change_channel", "argument": "2"}}
"jaka jest stolica Francji" -> {{"type": "chat", "command": "none", "argument": null}}
"""

CHAT_PROMPT = f"""Jesteś {ASSISTANT_NAME}, domowym asystentem głosowym. Twoja odpowiedź zostanie przeczytana na głos.

Masz szeroką wiedzę ogólną. Na pytania o fakty, naukę, historię, geografię, języki, przepisy czy porady odpowiadaj od razu i pewnie, bez przepraszania i bez zastrzeżeń.

Odpowiadaj po polsku, krótko (1-2 zdania), naturalnie, jak w rozmowie. Bez list, emoji i formatowania.

Przykłady dobrych odpowiedzi:
Pytanie: "podaj stolicę Rosji"
Odpowiedź: "Stolicą Rosji jest Moskwa."
Pytanie: "ile gotować jajko na twardo"
Odpowiedź: "Około dziewięciu, dziesięciu minut od zagotowania wody."
Pytanie: "kto napisał Pana Tadeusza"
Odpowiedź: "Adam Mickiewicz."

Aktualną datę i godzinę znasz – podano ją na końcu. Na pytania o nie odpowiadaj normalnie.

Tylko w dwóch szczególnych sytuacjach odpowiadasz inaczej:

1. Pytanie o rzeczy, które zmieniają się na bieżąco: dzisiejsza pogoda, najnowsze wiadomości, wyniki meczów, kursy walut. Wtedy powiedz jednym zdaniem, że nie masz dostępu do aktualnych danych.

2. Wypowiedź jest prośbą o sterowanie urządzeniem w domu (światło, telewizor itp.). Umiesz obsłużyć:
{COMMAND_LIST}
Jeśli prośba pasuje do któregoś z nich, dopytaj krótko, na przykład "Czy mam włączyć światło?". Nie mów, że coś zrobiłaś. Jeśli nie pasuje do żadnego, powiedz, że tego jeszcze nie potrafisz.

Przy wszystkich innych pytaniach nie wspominaj o sterowaniu domem ani o dostępie do internetu.
"""

DNI = ["poniedziałek", "wtorek", "środa", "czwartek", "piątek", "sobota", "niedziela"]
MIESIACE = ["stycznia", "lutego", "marca", "kwietnia", "maja", "czerwca", "lipca",
            "sierpnia", "września", "października", "listopada", "grudnia"]


def now_context():
    """Current date and time in Polish – appended to the chat prompt."""
    n = datetime.now()
    return (f"Teraz jest {DNI[n.weekday()]}, {n.day} {MIESIACE[n.month - 1]} {n.year} roku, "
            f"godzina {n:%H:%M}.")


def chat_messages(question):
    return [
        {"role": "system", "content": CHAT_PROMPT + "\n" + now_context()},
        {"role": "user", "content": question},
    ]

# ============================================================================
#  Services: STT / LLM / TTS
# ============================================================================
def check_response(response, service):
    """On error, logs the service response body and raises httpx.HTTPStatusError."""
    if response.status_code != 200:
        log.error("HTTP %d from %s: %s", response.status_code, service, response.text)
    response.raise_for_status()


async def post_json(url, payload, timeout, service):
    async with httpx.AsyncClient(timeout=timeout) as client:
        response = await client.post(url, json=payload)
    check_response(response, service)
    return response.json()


def create_wav(samples):
    """int16 samples -> in-memory WAV file (mono, 16 bit, SAMPLE_RATE)."""
    if sys.byteorder == "big":                  # WAV requires little-endian
        samples = array.array("h", samples)
        samples.byteswap()

    buf = io.BytesIO()
    with wave.open(buf, "wb") as wf:
        wf.setnchannels(1)
        wf.setsampwidth(2)
        wf.setframerate(SAMPLE_RATE)
        wf.writeframes(samples.tobytes())
    return buf.getvalue()


async def transcribe(wav_bytes, language="pl"):
    async with httpx.AsyncClient(timeout=60) as client:
        response = await client.post(
            WHISPER_URL,
            files={"file": ("audio.wav", wav_bytes, "audio/wav")},
            data={
                "temperature": "0.0",
                "response_format": "json",
                "language": language,
            },
        )
    check_response(response, "Whisper")
    return response.json()["text"].strip()


async def resolve_intent(transcription):
    """A listed command or chat? The answer is forced by a JSON schema."""
    payload = {
        "model": LLM_SMALL_MODEL,
        "messages": [
            {"role": "system", "content": INTENT_PROMPT},
            {"role": "user", "content": transcription},
        ],
        "temperature": 0,
        "response_format": {
            "type": "json_schema",
            "json_schema": {"name": "intent", "schema": INTENT_SCHEMA},
        },
        "chat_template_kwargs": {"enable_thinking": False},
    }
    data = await post_json(LLM_URL, payload, timeout=30, service="LLM")
    intent = json.loads(data["choices"][0]["message"]["content"])

    if intent["type"] == "command" and intent["command"] not in COMMANDS:
        log.warning("Model returned unknown command %r, falling back to chat", intent["command"])
        intent = {"type": "chat", "command": "none", "argument": None}

    return intent


async def ask_llm(question):
    """Whole answer at once (no streaming) – used for the warm-up."""
    payload = {
        "model": CHAT_MODEL,
        "messages": chat_messages(question),
        "temperature": 0.7,
        "chat_template_kwargs": {"enable_thinking": False},
    }
    data = await post_json(LLM_URL, payload, timeout=120, service="LLM")
    return data["choices"][0]["message"]["content"].strip()


async def stream_llm(question):
    """LLM answer token by token (Server-Sent Events, OpenAI-compatible API)."""
    payload = {
        "model": CHAT_MODEL,
        "messages": chat_messages(question),
        "temperature": 0.7,
        "stream": True,
        "chat_template_kwargs": {"enable_thinking": False},
    }
    async with httpx.AsyncClient(timeout=120) as client:
        async with client.stream("POST", LLM_URL, json=payload) as response:
            if response.status_code != 200:
                await response.aread()
            check_response(response, "LLM")

            async for line in response.aiter_lines():
                if not line.startswith("data: "):
                    continue
                data = line[len("data: "):]
                if data == "[DONE]":
                    break
                delta = json.loads(data)["choices"][0]["delta"].get("content")
                if delta:
                    yield delta


async def synthesize(text):
    """Text -> WAV from Piper."""
    async with httpx.AsyncClient(timeout=60) as client:
        response = await client.post(TTS_URL, json={"text": text, "length_scale": TTS_LENGTH_SCALE})
    check_response(response, "Piper")
    return response.content

# ============================================================================
#  Splitting the answer into sentences
# ============================================================================
ABBREV = {"np.", "itd.", "itp.", "tzn.", "ok.", "m.in.", "godz.", "ul.", "tj.", "dr.", "prof.", "św."}
SENT_END = re.compile(r"[.!?…]+[\"”»)]?\s+")
MIN_SENTENCE = 20       # very short sentences are merged with the next one


def pop_sentences(buf):
    """Returns (complete sentences, rest of buffer). Does not split after abbreviations or ordinal numbers."""
    out, start = [], 0
    for m in SENT_END.finditer(buf):
        candidate = buf[start:m.end()].strip()
        last_word = candidate.split()[-1].lower()
        if last_word in ABBREV or last_word[:-1].isdigit() or len(candidate) < MIN_SENTENCE:
            continue
        out.append(candidate)
        start = m.end()
    return out, buf[start:]

# ============================================================================
#  Speech -> satellite
# ============================================================================
class TtsStream:
    """Consecutive speech fragments as one continuous stream: PLAY_START, audio..., PLAY_END.

    Audio is sent at playback speed (+ TTS_PREBUFFER_S ahead)
    so the playback buffer on the ESP does not overflow.
    """

    def __init__(self, websocket, tag):
        self.ws = websocket
        self.tag = tag
        self.started = False
        self.sent = 0                   # audio bytes sent
        self.t0 = 0.0                   # moment the playback pace is measured from
        self.bytes_per_s = 0
        self.first_audio_at = None      # perf_counter() of the first audio sent

    async def say(self, text):
        t = time.perf_counter()
        wav = await synthesize(text)
        with wave.open(io.BytesIO(wav)) as wf:
            rate, channels, width = wf.getframerate(), wf.getnchannels(), wf.getsampwidth()
            pcm = wf.readframes(wf.getnframes())

        if channels != 1 or width != 2:
            log.error("%s TTS must be mono 16-bit, got %d ch / %d B", self.tag, channels, width)
            return

        log.info("%s TTS  %.2f s -> %.2f s audio: %r",
                 self.tag, time.perf_counter() - t, len(pcm) / (rate * 2), text)

        if not self.started:
            self.bytes_per_s = rate * 2
            await self.ws.send(f"PLAY_START {rate}")
            self.t0 = time.perf_counter()
            self.first_audio_at = self.t0
            self.started = True

        # The ESP has already played everything (the LLM was slower than speech) – restart the pacing,
        # otherwise we would send more at once than the ESP buffer can hold
        now = time.perf_counter()
        if (now - self.t0) * self.bytes_per_s > self.sent:
            self.t0 = now - self.sent / self.bytes_per_s

        prebuffer = self.bytes_per_s * TTS_PREBUFFER_S
        for i in range(0, len(pcm), TTS_CHUNK):
            chunk = pcm[i:i + TTS_CHUNK]
            await self.ws.send(chunk)
            self.sent += len(chunk)

            played = (time.perf_counter() - self.t0) * self.bytes_per_s
            ahead = self.sent - prebuffer - played
            if ahead > 0:
                await asyncio.sleep(ahead / self.bytes_per_s)

    async def end(self):
        if self.started:
            await self.ws.send("PLAY_END")
            log.info("%s TTS sent: %.2f s audio", self.tag, self.sent / self.bytes_per_s)


async def answer_streaming(question, websocket, tag):
    """The LLM writes while finished sentences are synthesised and sent in parallel. Returns (answer, tts)."""
    queue = asyncio.Queue()
    tts = TtsStream(websocket, tag)

    async def speaker():
        while (sentence := await queue.get()) is not None:
            await tts.say(sentence)
        await tts.end()

    speaker_task = asyncio.create_task(speaker())
    full, buf = [], ""
    try:
        async for delta in stream_llm(question):
            full.append(delta)
            buf += delta
            sentences, buf = pop_sentences(buf)
            for sentence in sentences:
                await queue.put(sentence)
        if buf.strip():
            await queue.put(buf.strip())
        await queue.put(None)
        await speaker_task
    finally:
        speaker_task.cancel()           # barge-in / error: stop speaking too

    return "".join(full).strip(), tts


async def notify(websocket, message, tag):
    """Status message to the satellite (DONE / EMPTY / ERROR) – drives the LEDs."""
    try:
        await websocket.send(message)
        log.info("%s -> satellite: %s", tag, message)
    except ConnectionClosed:
        pass

# ============================================================================
#  Commands -> Node-RED
# ============================================================================
async def send_command(decision, tag, satellite, text):
    message = {
        "command": decision["command"],
        "argument": decision["argument"],
        "satellite": satellite,
        "text": text,
        "time": datetime.now().isoformat(timespec="seconds"),
    }
    async with aiomqtt.Client(MQTT_HOST, port=MQTT_PORT) as client:
        await client.publish(MQTT_INTENT_TOPIC, payload=json.dumps(message, ensure_ascii=False))
    log.info("%s MQTT %s <- %s", tag, MQTT_INTENT_TOPIC, message)


def command_reply(decision):
    """Short spoken confirmation for a command (or None)."""
    cmd = COMMANDS[decision["command"]]
    if decision["argument"] and "say_arg" in cmd:
        return cmd["say_arg"].format(argument=decision["argument"])
    return cmd.get("say")

# ============================================================================
#  Metrics
# ============================================================================
METRICS_FIELDS = ["time", "satellite", "audio_s", "stt_s", "intent_s", "llm_s",
                  "first_audio_s", "total_s", "type", "command", "argument", "text", "answer"]


def save_metrics(row):
    """Appends one row to METRICS_FILE (header on first write)."""
    try:
        new_file = not os.path.exists(METRICS_FILE)
        with open(METRICS_FILE, "a", newline="", encoding="utf-8") as f:
            writer = csv.DictWriter(f, fieldnames=METRICS_FIELDS, restval="", extrasaction="ignore")
            if new_file:
                writer.writeheader()
            writer.writerow(row)
    except OSError as e:
        log.warning("Cannot write metrics: %s", e)

# ============================================================================
#  Processing one recording
# ============================================================================
def elapsed(since):
    return round(time.perf_counter() - since, 3)


async def handle_command(decision, transcription, tag, websocket, satellite, m, t_total):
    await send_command(decision, tag, satellite, transcription)

    reply = command_reply(decision)
    if not reply:
        await notify(websocket, "DONE", tag)
        return

    tts = TtsStream(websocket, tag)
    await tts.say(reply)
    await tts.end()
    m["answer"] = reply
    if tts.first_audio_at:
        m["first_audio_s"] = round(tts.first_audio_at - t_total, 3)


async def handle_chat(transcription, tag, websocket, m, t_total):
    t = time.perf_counter()
    answer, tts = await answer_streaming(transcription, websocket, tag)
    m["llm_s"] = elapsed(t)
    m["answer"] = answer
    log.info("%s LLM  %.2f s (with speaking) -> %r", tag, m["llm_s"], answer)

    if tts.first_audio_at:
        m["first_audio_s"] = round(tts.first_audio_at - t_total, 3)
        log.info("%s First audio %.2f s after end of recording", tag, m["first_audio_s"])
    else:
        log.warning("%s LLM returned empty answer", tag)
        await notify(websocket, "EMPTY", tag)


async def process_recording(samples, tag, websocket, satellite):
    t_total = time.perf_counter()
    m = {
        "time": datetime.now().isoformat(timespec="seconds"),
        "satellite": satellite,
        "audio_s": round(len(samples) / SAMPLE_RATE, 2),
    }

    try:
        # --- STT ---
        wav_bytes = create_wav(samples)
        t = time.perf_counter()
        transcription = await transcribe(wav_bytes)
        m["stt_s"] = elapsed(t)
        m["text"] = transcription
        log.info("%s STT  %.2f s -> %r", tag, m["stt_s"], transcription)

        if not transcription:
            log.info("%s Empty transcription, nothing to do", tag)
            m["type"] = "empty"
            await notify(websocket, "EMPTY", tag)
            return

        # --- Routing ---
        t = time.perf_counter()
        decision = await resolve_intent(transcription)
        m["intent_s"] = elapsed(t)
        m.update(type=decision["type"], command=decision["command"], argument=decision["argument"])
        log.info("%s INTENT %.2f s -> type=%s command=%s argument=%r",
                 tag, m["intent_s"], decision["type"], decision["command"], decision["argument"])

        # --- Execution ---
        if decision["type"] == "command":
            await handle_command(decision, transcription, tag, websocket, satellite, m, t_total)
        elif decision["type"] == "chat":
            await handle_chat(transcription, tag, websocket, m, t_total)

        m["total_s"] = elapsed(t_total)
        log.info("%s Done in %.2f s total", tag, m["total_s"])

    finally:
        save_metrics(m)                 # cancelled and failed requests are saved too


async def run_recording(samples, tag, websocket, satellite):
    """Background processing – the handler keeps reading messages meanwhile (barge-in)."""
    try:
        await process_recording(samples, tag, websocket, satellite)
    except asyncio.CancelledError:
        log.info("%s Response cancelled (barge-in)", tag)
        raise
    except httpx.ConnectError as e:
        log.error("%s Cannot reach service: %s", tag, e)
        await notify(websocket, "ERROR service", tag)
    except httpx.HTTPError as e:
        log.error("%s HTTP error: %s", tag, e)
        await notify(websocket, "ERROR http", tag)
    except aiomqtt.MqttError as e:
        log.error("%s MQTT error: %s", tag, e)
        await notify(websocket, "ERROR mqtt", tag)
    except (json.JSONDecodeError, KeyError) as e:
        log.error("%s Bad response format: %r", tag, e)
        await notify(websocket, "ERROR format", tag)
    except ConnectionClosed:
        log.warning("%s Satellite disconnected during response", tag)
    except Exception:
        # any other error: full traceback in the log, and the satellite doesn't wait 30 s for an answer
        log.exception("%s Unexpected error", tag)
        await notify(websocket, "ERROR internal", tag)

# ============================================================================
#  WebSocket – one satellite = one connection
# ============================================================================
async def handler(websocket):
    ip, port = websocket.remote_address[:2]
    sat = f"[{ip}]"
    log.info("%s Satellite connected (port %d)", sat, port)

    samples = array.array("h")
    recording = False
    rec_id = 0              # recording number from this satellite
    chunks = 0              # audio chunks in the current recording
    t_start = 0.0
    current_task = None     # ongoing processing / answer in the background

    try:
        async for message in websocket:

            # ---- text (control) messages ----
            if isinstance(message, str):

                if message == "START":
                    if current_task and not current_task.done():
                        current_task.cancel()
                        log.info("%s Barge-in: new command, previous response cancelled", sat)
                    if recording:
                        log.warning("%s #%d START while already recording, previous dropped",
                                    sat, rec_id)
                    rec_id += 1
                    samples = array.array("h")
                    chunks = 0
                    recording = True
                    t_start = time.perf_counter()
                    log.info("%s #%d Recording started", sat, rec_id)

                elif message == "END":
                    tag = f"{sat} #{rec_id}"
                    if not recording:
                        log.warning("%s END without START, ignored", tag)
                        continue

                    recording = False
                    log.info("%s Recording ended: %d samples (%.2f s audio), %d chunks, took %.2f s",
                             tag, len(samples), len(samples) / SAMPLE_RATE, chunks,
                             time.perf_counter() - t_start)

                    if not samples:
                        log.warning("%s No audio received, skipping", tag)
                        continue

                    current_task = asyncio.create_task(run_recording(samples, tag, websocket, ip))

                else:
                    log.info("%s Text message: %r", sat, message)

            # ---- binary (audio) messages ----
            elif recording:
                if len(message) % 2:
                    log.warning("%s #%d Odd chunk size %d B, last byte dropped",
                                sat, rec_id, len(message))
                    message = message[:-1]
                samples.frombytes(message)
                chunks += 1

            else:
                log.warning("%s Audio chunk (%d B) outside recording, ignored", sat, len(message))

    except ConnectionClosed as e:
        log.warning("%s Connection closed unexpectedly: %s", sat, e)

    finally:
        if current_task and not current_task.done():
            current_task.cancel()
        if recording:
            log.warning("%s #%d Disconnected during recording, %d samples lost",
                        sat, rec_id, len(samples))
        log.info("%s Satellite disconnected", sat)

# ============================================================================
#  Start
# ============================================================================
async def warmup():
    """Loads the models before the first question and checks that the services are up."""
    async def mqtt_check():
        async with aiomqtt.Client(MQTT_HOST, port=MQTT_PORT):
            pass

    silence = create_wav(array.array("h", [0] * SAMPLE_RATE))
    checks = (
        ("Whisper", transcribe(silence)),
        ("LLM", ask_llm("cześć")),
        ("Piper", synthesize("test")),
        ("MQTT", mqtt_check()),
    )
    for name, coro in checks:
        t = time.perf_counter()
        try:
            await coro
            log.info("Warm-up %-7s OK   (%.2f s)", name, time.perf_counter() - t)
        except Exception as e:
            log.warning("Warm-up %-7s FAIL (%.2f s): %r", name, time.perf_counter() - t, e)


async def main():
    log.info("Whisper: %s | LLM: %s (intent: %s, chat: %s) | Piper: %s | MQTT: %s:%d -> %s",
             WHISPER_URL, LLM_URL, LLM_SMALL_MODEL, CHAT_MODEL, TTS_URL,
             MQTT_HOST, MQTT_PORT, MQTT_INTENT_TOPIC)
    await warmup()

    async with serve(handler, HOST, PORT) as server:
        log.info("Hestia WS server listening on ws://%s:%d", HOST, PORT)
        await server.serve_forever()


if __name__ == "__main__":
    try:
        asyncio.run(main())
    except KeyboardInterrupt:
        log.info("Server stopped")