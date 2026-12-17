"""Hestia: satelita -> Whisper -> router (Qwen) -> komenda MQTT albo odpowiedź Bielika -> Piper -> satelita"""

import asyncio
import csv
import io
import json
import logging
import os
import re
import time
import wave
from datetime import datetime

import aiomqtt
import httpx
from websockets.asyncio.server import serve
from websockets.exceptions import ConnectionClosed

from prompts import CHAT_PROMPT, COMMANDS, INTENT_PROMPT

# ---- settings----
WHISPER_URL = os.environ["WHISPER_URL"]
LLM_URL = os.environ["LLM_URL"]
TTS_URL = os.environ["TTS_URL"]
INTENT_MODEL = os.environ["LLM_INTENT_MODEL"]
CHAT_MODEL = os.environ["LLM_CHAT_MODEL"]
MQTT_HOST = os.environ["MQTT_HOST"]
MQTT_PORT = int(os.environ["MQTT_PORT"])
MQTT_TOPIC = os.environ["MQTT_INTENT_TOPIC"]
LANGUAGE = os.environ["STT_LANGUAGE"]
TTS_LENGTH_SCALE = float(os.environ["TTS_LENGTH_SCALE"])

PORT = 8765
SAMPLE_RATE = 16000
TTS_CHUNK = 2048
TTS_PREBUFFER_S = 0.5

MIN_SENTENCE = 20
METRICS_FILE = "/data/metrics.csv"
METRICS_FIELDS = ["time", "satellite", "audio_s", "stt_s", "intent_s", "llm_s", "first_audio_s", "total_s", "type", "command", "argument", "text", "answer"]

INTENT_SCHEMA = {
    "type": "object",
    "properties": {
        "type": {"enum": ["command", "chat"]},
        "command": {"enum": [*COMMANDS, "none"]},
        "argument": {"type": ["string", "null"]},
    },
    "required": ["type", "command", "argument"],
}

DAYS = ["poniedziałek", "wtorek", "środa", "czwartek", "piątek", "sobota", "niedziela"]
MONTHS = ["stycznia", "lutego", "marca", "kwietnia", "maja", "czerwca", "lipca", "sierpnia", "września", "października", "listopada", "grudnia"]

ABBREV = {"np.", "itd.", "itp.", "tzn.", "ok.", "m.in.", "godz.", "ul.", "tj.", "dr.", "prof.", "św."}
SENTENCE_END = re.compile(r"[.!?…]+[\"”»)]?\s+")

logging.basicConfig(level=logging.INFO, format="%(asctime)s %(levelname)-5s %(message)s", datefmt="%H:%M:%S")
logging.getLogger("httpx").setLevel(logging.WARNING)
logging.getLogger("websockets").setLevel(logging.WARNING)
log = logging.getLogger("hestia")

# keep alive
http = httpx.AsyncClient(timeout=httpx.Timeout(120, connect=5), limits=httpx.Limits(keepalive_expiry=2))

def elapsed(since):
    return round(time.perf_counter() - since, 3)

def check(response):
    if response.is_error:
        log.error("HTTP %d z %s: %s", response.status_code, response.url, response.text)
    response.raise_for_status()

async def transcribe(audio):
    wav = io.BytesIO()
    with wave.open(wav, "wb") as f:
        f.setnchannels(1)
        f.setsampwidth(2)
        f.setframerate(SAMPLE_RATE)
        f.writeframes(audio)

    response = await http.post(
        WHISPER_URL,
        files={"file": ("audio.wav", wav.getvalue(), "audio/wav")},
        data={"temperature": "0.0", "response_format": "json", "language": LANGUAGE},
    )
    check(response)
    return response.json()["text"].strip()

async def resolve_intent(text):
    response = await http.post(LLM_URL, json={
        "model": INTENT_MODEL,
        "messages": [{"role": "system", "content": INTENT_PROMPT}, {"role": "user", "content": text}],
        "temperature": 0,
        "response_format": {"type": "json_schema", "json_schema": {"name": "intent", "schema": INTENT_SCHEMA}},
        "chat_template_kwargs": {"enable_thinking": False},
    })
    check(response)
    intent = json.loads(response.json()["choices"][0]["message"]["content"])
    if intent["type"] == "chat" or intent["command"] not in COMMANDS:
        return {"type": "chat", "command": "none", "argument": None}
    return intent

async def stream_llm(question):
    now = datetime.now()
    date = f"Teraz jest {DAYS[now.weekday()]}, {now.day} {MONTHS[now.month - 1]} {now.year} roku, godzina {now:%H:%M}."
    payload = {
        "model": CHAT_MODEL,
        "messages": [{"role": "system", "content": f"{CHAT_PROMPT}\n\n{date}"}, {"role": "user", "content": question}],
        "stream": True,
    }
    async with http.stream("POST", LLM_URL, json=payload) as response:
        if response.is_error:
            await response.aread()
        check(response)
        async for line in response.aiter_lines():
            if line.startswith("data: ") and line != "data: [DONE]":
                yield json.loads(line[6:])["choices"][0]["delta"].get("content") or ""

async def synthesize(text):
    response = await http.post(TTS_URL, json={"text": text, "length_scale": TTS_LENGTH_SCALE})
    check(response)
    with wave.open(io.BytesIO(response.content)) as f:
        return f.getframerate(), f.readframes(f.getnframes())

async def send_command(intent, satellite, text):
    message = {"command": intent["command"], "argument": intent["argument"], "satellite": satellite,
               "text": text, "time": datetime.now().isoformat(timespec="seconds")}
    async with aiomqtt.Client(MQTT_HOST, port=MQTT_PORT) as client:
        await client.publish(MQTT_TOPIC, json.dumps(message, ensure_ascii=False))

def split_sentences(text):
    """Zwraca (gotowe zdania, resztę); nie dzieli po skrótach, liczbach porządkowych i bardzo krótkich zdaniach."""
    sentences, start = [], 0
    for match in SENTENCE_END.finditer(text):
        sentence = text[start:match.end()].strip()
        last_word = sentence.split()[-1].lower()
        if len(sentence) >= MIN_SENTENCE and last_word not in ABBREV and not last_word[:-1].isdigit():
            sentences.append(sentence)
            start = match.end()
    return sentences, text[start:]

async def generate_answer(question, queue):
    """Wrzuca do kolejki zdania, gdy tylko są gotowe. Zwraca całą odpowiedź."""
    answer = rest = ""
    async for delta in stream_llm(question):
        answer += delta
        sentences, rest = split_sentences(rest + delta)
        for sentence in sentences:
            queue.put_nowait(sentence)
    if rest.strip():
        queue.put_nowait(rest.strip())
    return answer.strip()

def command_reply(intent):
    command, argument = COMMANDS[intent["command"]], intent["argument"]
    template = (argument and command.get("say_arg")) or command.get("say", "")
    return template.replace("{argument}", argument or "")

async def speak(ws, queue):
    """Czyta zdania z kolejki aż do None i wysyła mowę w tempie odtwarzania. Zwraca czas pierwszego dźwięku."""
    first_audio, start, sent = None, 0, 0
    while (text := await queue.get()) is not None:
        rate, pcm = await synthesize(text)
        if first_audio is None:
            await ws.send(f"PLAY_START {rate}")
            first_audio = start = time.perf_counter()

        bytes_per_s = rate * 2
        start = max(start, time.perf_counter() - sent / bytes_per_s)     # przerwa między zdaniami: licz tempo od nowa
        for i in range(0, len(pcm), TTS_CHUNK):
            chunk = pcm[i:i + TTS_CHUNK]
            await ws.send(chunk)
            sent += len(chunk)
            await asyncio.sleep(max(0, sent / bytes_per_s - TTS_PREBUFFER_S - (time.perf_counter() - start)))

    if first_audio:
        await ws.send("PLAY_END")
    return first_audio

def save_metrics(row):
    try:
        with open(METRICS_FILE, "a", newline="", encoding="utf-8") as f:
            writer = csv.DictWriter(f, METRICS_FIELDS)
            if f.tell() == 0:
                writer.writeheader()
            writer.writerow(row)
    except OSError as e:
        log.warning("Can't save metrics: %s", e)

async def process(ws, audio, satellite, tag, m):
    t_total = t = time.perf_counter()
    text = m["text"] = await transcribe(audio)
    m["stt_s"] = elapsed(t)
    log.info("%s STT %.2f s: %r", tag, m["stt_s"], text)
    if not text:
        m["type"] = "empty"
        await ws.send("EMPTY")
        return

    t = time.perf_counter()
    intent = await resolve_intent(text)
    m.update(intent, intent_s=elapsed(t))
    log.info("%s INTENT %.2f s: %s", tag, m["intent_s"], intent)

    queue = asyncio.Queue()
    speaker = asyncio.create_task(speak(ws, queue))
    try:
        t = time.perf_counter()
        if intent["type"] == "command":
            await send_command(intent, satellite, text)
            m["answer"] = command_reply(intent)
            if m["answer"]:
                queue.put_nowait(m["answer"])
        else:
            m["answer"] = await generate_answer(text, queue)
        queue.put_nowait(None)
        first_audio = await speaker
    finally:
        speaker.cancel()

    if intent["type"] == "chat":
        m["llm_s"] = elapsed(t)
    if first_audio:
        m["first_audio_s"] = round(first_audio - t_total, 3)
    else:
        await ws.send("DONE" if intent["type"] == "command" else "EMPTY")
    m["total_s"] = elapsed(t_total)
    log.info("%s ODPOWIEDŹ (dźwięk po %s s, całość %.2f s): %r", tag, m.get("first_audio_s"), m["total_s"], m["answer"])

async def run(ws, audio, satellite, tag):
    m = {"time": datetime.now().isoformat(timespec="seconds"), "satellite": satellite,
         "audio_s": round(len(audio) / 2 / SAMPLE_RATE, 2)}
    try:
        await process(ws, audio, satellite, tag, m)
    except ConnectionClosed:
        log.warning("%s Satelita rozłączyła się w trakcie odpowiedzi", tag)
    except Exception as e:
        log.exception("%s Błąd", tag)
        try:
            await ws.send(f"ERROR {type(e).__name__}")
        except ConnectionClosed:
            pass
    finally:
        save_metrics(m)

async def handler(ws):
    satellite = ws.remote_address[0]
    audio, task, number = None, None, 0
    log.info("[%s] Połączono", satellite)
    try:
        async for message in ws:
            if message == "START":
                if task:
                    task.cancel()
                audio = bytearray()
            elif message == "END" and audio:
                number += 1
                task = asyncio.create_task(run(ws, bytes(audio), satellite, f"[{satellite}] #{number}"))
                audio = None
            elif isinstance(message, bytes) and audio is not None:
                audio += message
    except ConnectionClosed:
        pass
    finally:
        if task:
            task.cancel()
        log.info("[%s] Rozłączono", satellite)

async def main():
    async with serve(handler, "0.0.0.0", PORT) as server:
        log.info("Hestia słucha na porcie %d (router: %s, rozmowa: %s)", PORT, INTENT_MODEL, CHAT_MODEL)
        await server.serve_forever()

if __name__ == "__main__":
    asyncio.run(main())