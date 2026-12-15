# Alexa-like – lokalny asystent głosowy

Asystent głosowy w stylu Alexy, który działa w całości w sieci domowej. Satelita z ESP32-S3 nasłuchuje słowa wybudzającego i przesyła nagranie na serwer. Tam mowa jest zamieniana na tekst, rozpoznawana jest intencja, a odpowiedź wraca na głośnik satelity. Dźwięk ani tekst nie trafiają do chmury.

Projekt powstaje w ramach pracy inżynierskiej *„Implementacja lokalnego asystenta głosowego wykorzystującego LLM”*.

## Co potrafi

- **Polecenia**, np. „zapal światło”, „przełącz na trójkę”: trafiają przez MQTT do Node-RED, a Hestia potwierdza je głosem.
- **Pytania i rozmowa**: odpowiada LLM, a mowa jest syntezowana zdanie po zdaniu, więc odtwarzanie zaczyna się, zanim model skończy pisać.
- **Przerywanie odpowiedzi**: słowo wybudzające w trakcie mówienia ucisza Hestię i zaczyna nowe nagranie.
- **Sygnalizacja stanu** na pierścieniu LED i dźwięk po wybudzeniu.
- **Wiele satelitów**: każdy ma własne połączenie WebSocket z serwerem.
- **Pomiary czasów** każdego etapu zapisywane do pliku CSV.

## Jak to działa

```mermaid
flowchart LR
    subgraph SAT["Satelita (ESP32-S3)"]
        MIC["2x mikrofon"] --> AFE["ESP-SR: wake word + VAD"]
        SPK["Głośnik"]
    end
    subgraph SRV["Serwer (Docker Compose)"]
        VS["voice-server (Python)"]
        STT["whisper.cpp"]
        LLM["llama.cpp"]
        TTS["Piper"]
        MQTT["Mosquitto"]
        NR["Node-RED"]
    end
    AFE -->|"WebSocket: audio 16 kHz"| VS
    VS -->|"WebSocket: mowa 22,05 kHz"| SPK
    VS <-->|"mowa na tekst"| STT
    VS <-->|"intencja i odpowiedź"| LLM
    VS <-->|"tekst na mowę"| TTS
    VS -->|"hestia/intent"| MQTT
    MQTT --> NR
```

1. Satelita wykrywa słowo wybudzające (**„Alexa”**) i zaczyna wysyłać dźwięk.
2. Po ok. 0,6 s ciszy kończy nagranie.
3. Whisper zamienia mowę na tekst.
4. LLM klasyfikuje wypowiedź jako `command` albo `chat`. Format odpowiedzi wymusza schemat JSON.
5. Polecenie trafia na MQTT, a pytanie z powrotem do LLM.
6. Piper generuje mowę, którą serwer odsyła do satelity.

## Struktura repozytorium

```text
firmware/                  oprogramowanie satelity (ESP-IDF)
└── main/
    ├── config.h           piny, Wi-Fi, adres serwera, głośność
    ├── main.c             zadania: mikrofony, detekcja, wysyłanie, odtwarzanie
    ├── handlers.c         obsługa Wi-Fi i WebSocket
    ├── inits.c            inicjalizacja peryferiów
    └── leds.c             animacje pierścienia LED
server/
├── compose.yaml           wszystkie usługi
├── .env                   porty, obrazy, modele, ścieżki
├── voice_server/          główny serwer (server.py)
├── speech_to_text/        modele Whisper i Silero VAD (Git LFS)
├── llm_server/            models.ini; tu trafia plik .gguf
├── text_to_speech/        Piper i głos pl_PL-gosia-medium (Git LFS)
├── mqtt_broker/           konfiguracja Mosquitto
└── intent_handler/        dane Node-RED
documents/
├── alexa-like-pcb/        projekt płytki w KiCad, zdjęcia RTG
└── presentation2_hestia.* prezentacja projektu
```

## Sprzęt

**Serwer:** komputer z kartą NVIDIA. Projekt jest rozwijany na RTX 4050 z 6 GB VRAM.

**Satelita:** własna płytka PCB z następującymi elementami:

| Element | Model | Piny ESP32-S3 |
|---|---|---|
| Mikrokontroler | Seeed Studio XIAO ESP32-S3 | – |
| Mikrofony I2S | 2x ICS-43434 | BCLK 3, WS 1, DIN 2 |
| Wzmacniacz I2S | MAX98357A | BCLK 9, LRCLK 7, DIN 8, SD 44 |
| Pierścień LED | 8x WS2812B | 4 |

<img src="documents/alexa-like-pcb/xray/1.png" alt="Zdjęcie RTG fragmentu płytki satelity" width="380">

## Uruchomienie serwera

Wymagania: Docker z Compose, sterowniki NVIDIA, [NVIDIA Container Toolkit](https://docs.nvidia.com/datacenter/cloud-native/container-toolkit/latest/install-guide.html) i [Git LFS](https://git-lfs.com).

1. Sklonuj repozytorium razem z modelami STT i TTS (ok. 0,9 GB):

   ```bash
   git lfs install
   git clone https://github.com/delux444/alexa-like.git
   cd alexa-like
   git lfs pull
   ```

2. Pobierz model LLM. Nie ma go w repozytorium. Plik musi nazywać się `Qwen3.5-9B-UD-Q3_K_XL.gguf` i leżeć w `server/llm_server/`. Możesz go pobrać z [unsloth/Qwen3.5-9B-GGUF](https://huggingface.co/unsloth/Qwen3.5-9B-GGUF):

   ```bash
   pip install -U huggingface_hub
   hf download unsloth/Qwen3.5-9B-GGUF Qwen3.5-9B-UD-Q3_K_XL.gguf --local-dir server/llm_server
   ```

3. Uruchom usługi:

   ```bash
   cd server
   docker compose up -d --build
   docker compose logs -f voice-server
   ```

Przy starcie serwer sprawdza po kolei Whisper, LLM, Piper i MQTT. Przy każdym powinno pojawić się `Warm-up ... OK`. `FAIL` przy LLM tuż po starcie może oznaczać, że model jeszcze się ładuje; wtedy wystarczy `docker compose restart voice-server`.

| Usługa | Kontener | Port na hoście |
|---|---|---|
| Serwer głosowy (WebSocket) | `hestia-server` | 8765 |
| whisper.cpp | `whisper` | 3330 |
| llama.cpp | `llamacpp` | 3331 |
| Piper | `piper-http` | 3332 |
| Mosquitto | `mosquitto-eclipse` | 3334 |
| Node-RED | `nodered` | 3335 |

Porty zmienisz w `server/.env`.

> [!WARNING]
> Usługi nie mają uwierzytelniania, a Mosquitto przyjmuje anonimowe połączenia. Uruchamiaj je tylko w zaufanej sieci lokalnej i nie wystawiaj portów do internetu.

## Wgranie firmware

Wymagania: [ESP-IDF](https://docs.espressif.com/projects/esp-idf/en/latest/esp32s3/get-started/index.html) 6.1.1 (z tą wersją zapisano konfigurację projektu).

1. W `firmware/main/config.h` ustaw sieć Wi-Fi i adres serwera:

   ```c
   #define WIFI_SSID   "nazwa_sieci"
   #define WIFI_PASS   "haslo"
   #define WS_URI      "ws://192.168.0.200:8765"
   ```

   Nie commituj pliku z prawdziwym hasłem.

2. Zbuduj i wgraj program:

   ```bash
   cd firmware
   idf.py build
   idf.py -p /dev/ttyACM0 flash monitor
   ```

Plik `sdkconfig` jest już ustawiony na ESP32-S3. Nie uruchamiaj `idf.py set-target`, bo wygeneruje go od nowa. Słowo wybudzające zmienisz w `idf.py menuconfig`, w ustawieniach ESP Speech Recognition.

Gdy w logach pojawi się `Ready – say your wake word`, powiedz „Alexa”, a po sygnale wydaj polecenie.

## Stany pierścienia LED

| Wygląd | Znaczenie |
|---|---|
| Biały, pulsuje | Start, łączenie z Wi-Fi |
| Pomarańczowy błysk co 2 s | Brak połączenia z serwerem |
| Zgaszony | Czeka na słowo wybudzające |
| Niebieski, reaguje na głos | Słucha |
| Tęcza | Czeka na odpowiedź serwera |
| Turkusowy, reaguje na mowę | Odpowiada |
| 2 zielone błyski | Polecenie wykonane (bez odpowiedzi głosowej) |
| Pojedynczy pomarańczowy błysk | Nic nie rozpoznano |
| 3 czerwone mignięcia | Błąd albo brak odpowiedzi przez 30 s |

## Polecenia

| ID | Przykład | Argument |
|---|---|---|
| `light_on` | „zapal światło” | – |
| `light_off` | „wyłącz światło” | – |
| `change_channel` | „przełącz na dwójkę” | numer kanału |

Serwer publikuje rozpoznane polecenie na temacie `hestia/intent`:

```json
{
  "command": "change_channel",
  "argument": "2",
  "satellite": "192.168.0.151",
  "text": "przełącz na dwójkę",
  "time": "2026-12-15T16:20:00"
}
```

Za wykonanie odpowiada Node-RED (`http://<adres-serwera>:3335`). Przepływów nie ma w repozytorium, więc trzeba utworzyć własny: węzeł `mqtt in` z brokerem `mqtt-broker:1883` i tematem `hestia/intent`, a dalej obsługa wybranego urządzenia.

**Nowe polecenie** dodasz w słowniku `COMMANDS` w `server/voice_server/server.py`:

```python
"gate_close": {
    "desc": "zamknij bramę",       # opis dla modelu
    "say": "Zamykam bramę.",       # potwierdzenie głosowe
},
```

Następnie przebuduj serwer (`docker compose up -d --build voice-server`) i obsłuż nowe ID w Node-RED.

## Protokół WebSocket

| Kierunek | Wiadomość | Znaczenie |
|---|---|---|
| satelita → serwer | `START` | początek nagrania |
| satelita → serwer | ramki binarne | PCM 16 bit, mono, 16 kHz |
| satelita → serwer | `END` | koniec nagrania |
| serwer → satelita | `PLAY_START <rate>` | początek mowy i jej częstotliwość próbkowania |
| serwer → satelita | ramki binarne | PCM 16 bit, mono |
| serwer → satelita | `PLAY_END` | koniec mowy |
| serwer → satelita | `DONE` | polecenie wykonane, bez odpowiedzi głosowej |
| serwer → satelita | `EMPTY` | nic nie rozpoznano |
| serwer → satelita | `ERROR <powód>` | błąd: `service`, `http`, `mqtt`, `format`, `internal` |

## Konfiguracja serwera głosowego

Najważniejsze zmienne środowiskowe czytane przez `server.py`. Ustawia się je w sekcji `environment` usługi `voice-server` w `compose.yaml`.

| Zmienna | Domyślnie | Opis |
|---|---|---|
| `LLM_INTENT_MODEL` | `Qwen3.5-9B-UD-Q3_K_XL` | model rozpoznający intencje |
| `LLM_CHAT_MODEL` | `Qwen3.5-9B-UD-Q3_K_XL` | model do rozmowy |
| `ASSISTANT_NAME` | `Hestia` | imię asystenta |
| `MQTT_INTENT_TOPIC` | `hestia/intent` | temat MQTT dla poleceń |
| `TTS_LENGTH_SCALE` | `0.8` | tempo mowy, mniej = szybciej |

Nazwa modelu musi odpowiadać sekcji w `server/llm_server/models.ini`.

## Wydajność

Średnie z 11 rozpoznanych wypowiedzi (9 pytań, 2 polecenia) z 15.12.2026, liczone na serwerze od odebrania końca nagrania:

| Etap | Czas |
|---|---|
| Rozpoznanie mowy (Whisper) | 0,21 s |
| Klasyfikacja intencji (LLM) | 1,31 s |
| Początek odpowiedzi głosowej – polecenie | 1,58 s |
| Początek odpowiedzi głosowej – pytanie | 2,83 s |

Celem projektu jest reakcja poniżej 2 s. Polecenia go spełniają, pytania jeszcze nie. Najdłuższym mierzonym osobno etapem przed odpowiedzią jest klasyfikacja intencji.

Kolejne pomiary trafiają do `server/voice_server/data/metrics.csv`. Plik zawiera też treść wypowiedzi i odpowiedzi.

## Ograniczenia

- Satelita nie ma kasowania echa (AEC), więc wybudzenie w trakcie odpowiedzi może działać gorzej.
- Każde pytanie jest niezależne: asystent nie pamięta wcześniejszej rozmowy.
- Asystent nie ma dostępu do bieżących danych, takich jak pogoda czy wiadomości.
- Obsługiwany jest tylko język polski.

## Autor

Karol Bieżuński
