# Hestia – lokalny asystent głosowy

Asystent głosowy w stylu Alexy, który działa w całości w sieci domowej. Satelita z ESP32-S3 czeka na słowo wybudzające i wysyła nagranie na serwer, a serwer odsyła odpowiedź głosową. Dźwięk ani tekst nie trafiają do chmury.

Projekt powstaje w ramach pracy inżynierskiej *„Implementacja lokalnego asystenta głosowego wykorzystującego LLM”*.

## Jak to działa

```mermaid
flowchart LR
    SAT["Satelita (ESP32-S3)<br/>wake word + VAD"] <-->|"WebSocket: audio"| SRV["server (Python)"]
    SRV <-->|"mowa na tekst"| STT["whisper.cpp"]
    SRV <-->|"intencja"| QWEN["llama.cpp: Qwen3 0.6B"]
    SRV <-->|"odpowiedź"| BIELIK["llama.cpp: Bielik 11B"]
    SRV <-->|"tekst na mowę"| TTS["Piper"]
    SRV -->|"MQTT: hestia/intent"| NR["Node-RED"]
```

1. Po słowie **„Alexa”** satelita nagrywa, aż zapadnie ok. 0,6 s ciszy.
2. Whisper zamienia mowę na tekst, a Qwen decyduje, czy to polecenie, czy pytanie.
3. Polecenie trafia przez MQTT do Node-RED, a na pytanie odpowiada Bielik.
4. Piper czyta odpowiedź zdanie po zdaniu, więc mowa zaczyna się, zanim model skończy pisać.

Odpowiedź można przerwać, mówiąc ponownie „Alexa”. Do serwera może podłączyć się wiele satelit.

## Struktura

```text
firmware/main/     oprogramowanie satelity (ESP-IDF)
server/
├── compose.yaml   wszystkie usługi
├── .env           modele, porty, ścieżki, tempo mowy
├── serve/         główny serwer: server.py, prompts.py (polecenia i prompty)
├── stt/  tts/     modele Whisper i Piper (Git LFS)
├── llm/           models.ini i pliki .gguf
├── broker/        Mosquitto
├── intent/        Node-RED
└── mdns/          ogłaszanie serwera w sieci jako hestia.local
documents/         projekt płytki (KiCad), prezentacja
```

## Sprzęt

**Serwer:** komputer z Linuksem i kartą NVIDIA. Projekt jest rozwijany na RTX 4050 z 6 GB VRAM.

**Satelita:** własna płytka PCB.

| Element | Model | Piny |
|---|---|---|
| Mikrokontroler | Seeed Studio XIAO ESP32-S3 | – |
| Mikrofony I2S | 2x ICS-43434 | BCLK 3, WS 1, DIN 2 |
| Wzmacniacz I2S | MAX98357A | BCLK 9, LRCLK 7, DIN 8, SD 44 |
| Pierścień LED | 8x WS2812B | 4 |

<img src="documents/alexa-like-pcb/xray/1.png" alt="Zdjęcie RTG fragmentu płytki satelity" width="380">

## Uruchomienie serwera

Wymagania: Docker z Compose, sterowniki NVIDIA, [NVIDIA Container Toolkit](https://docs.nvidia.com/datacenter/cloud-native/container-toolkit/latest/install-guide.html) i [Git LFS](https://git-lfs.com).

```bash
git lfs install
git clone https://github.com/delux444/alexa-like.git
cd alexa-like/server

# modele LLM (ok. 4,8 GB), nie ma ich w repozytorium
python -m venv .venv
source .venv/bin/activate
pip install -U huggingface_hub
hf download Qwen/Qwen3-0.6B-GGUF Qwen3-0.6B-Q8_0.gguf --local-dir llm
hf download hf://speakleash/Bielik-Minitron-7B-v3.0-Instruct-GGUF/minitron-Bielik-7B-v3.0-Instruct-GGUF.Q4_K_M.gguf --local-dir llm

rm -r .venv/

docker compose up -d --build
docker compose logs -f server
```

Serwer jest gotowy, gdy w logu pojawi się `Hestia słucha na porcie 8765`. Pierwsze pytanie trwa dłużej, bo dopiero wtedy ładuje się Bielik.

Jeśli komputer ma zaporę, odblokuj **UDP 5353** (mDNS), bo inaczej satelita nie znajdzie serwera.

> [!WARNING]
> Usługi nie mają uwierzytelniania. Uruchamiaj je tylko w zaufanej sieci lokalnej i nie wystawiaj portów do internetu.

## Uruchomienie satelity

Wymagania: [ESP-IDF](https://docs.espressif.com/projects/esp-idf/en/latest/esp32s3/get-started/index.html) 6.1.1.

```bash
cd firmware
idf.py build
idf.py -p /dev/ttyACM0 flash monitor
```

Nie uruchamiaj `idf.py set-target`, bo nadpisze gotową konfigurację w `sdkconfig`.

1. Połącz się telefonem z siecią **`Hestia-Setup`** i wybierz domowe Wi-Fi.
2. Satelita sama znajdzie serwer. Gdy diody zgasną, powiedz „Alexa”.

**Zmiana sieci:** przytrzymaj przycisk BOOT przez 5 s na działającej satelicie. Portal otworzy się też sam, jeśli przy starcie zapisana sieć jest niedostępna.

| Diody | Znaczenie |
|---|---|
| Białe miganie | start, łączenie z Wi-Fi albo portal |
| Pomarańczowe miganie | szuka serwera lub straciła połączenie |
| Zgaszone | czeka na „Alexa” |
| Niebieskie | słucha |
| Fioletowe miganie | czeka na odpowiedź |
| Turkusowe | mówi |
| Zielone miganie | polecenie wykonane (bez odpowiedzi głosowej) |
| Krótko pomarańczowe | nic nie rozpoznano |
| Czerwone miganie | błąd |

## Polecenia

Obecnie działają `light_on` („zapal światło”) i `light_off` („zgaś światło”). Serwer publikuje je na temacie `hestia/intent`:

```json
{"command": "light_on", "argument": null, "satellite": "192.168.0.151", "text": "zapal światło", "time": "2026-12-17T16:20:00"}
```

Wykonaniem zajmuje się Node-RED (`http://<adres-serwera>:3335`): węzeł `mqtt in`, broker `broker:1883`, temat `hestia/intent`.

Nowe polecenie dodasz w `server/serve/prompts.py`:

```python
"gate_close": {"desc": "zamknij bramę", "say": "Zamykam bramę."},
```

Potem zrób `docker compose up -d --build server` i obsłuż nowe ID w Node-RED.

## Konfiguracja

Modele, porty, tempo mowy i nazwę asystenta zmienisz w `server/.env`, a potem `docker compose up -d`. Nazwy modeli muszą odpowiadać sekcjom w `server/llm/models.ini`.

Czasy każdego etapu zapisują się w `server/serve/data/metrics.csv`. Plik zawiera też treść wypowiedzi i odpowiedzi, więc nie dodawaj go do repozytorium.

<details>
<summary>Protokół WebSocket</summary>

Dźwięk to ramki binarne: PCM 16 bit, mono. Satelita wysyła 16 kHz, serwer podaje częstotliwość w `PLAY_START`.

| Kierunek | Wiadomość | Znaczenie |
|---|---|---|
| satelita → serwer | `START`, audio, `END` | nagranie |
| serwer → satelita | `PLAY_START <Hz>`, audio, `PLAY_END` | odpowiedź głosowa |
| serwer → satelita | `DONE` | polecenie wykonane, bez odpowiedzi głosowej |
| serwer → satelita | `EMPTY` | nic nie rozpoznano |
| serwer → satelita | `ERROR <nazwa>` | błąd |

</details>

## Ograniczenia

- Satelita nie kasuje echa, więc wybudzenie w trakcie odpowiedzi może działać gorzej.
- Asystent nie pamięta wcześniejszej rozmowy i nie ma dostępu do bieżących danych, np. pogody.
- Modele obsługują jedno zapytanie naraz, więc przy kilku satelitach druga może chwilę poczekać.
- Obsługiwany jest tylko język polski.

## Autor

Karol Bieżuński
