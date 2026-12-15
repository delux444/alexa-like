#include "inits.h"
#include "handlers.h"
#include "config.h"
#include "leds.h"

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/idf_additions.h"     // xTaskCreatePinnedToCoreWithCaps

/* =========================================================================
 *  Hestia satellite
 *
 *  feed   : I2S microphones -> AFE
 *  detect : AFE -> wake word + VAD -> record buffer
 *  send   : record buffer -> server (START, audio..., END)
 *  play   : playback buffer -> speaker (+ wake sound, barge-in)
 *  led    : animations (leds.c)
 * ========================================================================= */

static const char *TAG_MAIN  = "main";
static const char *TAG_FEED  = "feed";
static const char *TAG_FETCH = "fetch";
static const char *TAG_SEND  = "send";
static const char *TAG_PLAY  = "play";

static TaskHandle_t feed_task_handle  = NULL;
static TaskHandle_t fetch_task_handle = NULL;
static TaskHandle_t play_task_handle  = NULL;

static volatile bool play_wake_sound = false;   // fetch_task -> play_task: play the wake sound

static void feed_task(void *arg);
static void fetch_task(void *arg);
static void send_task(void *arg);
static void play_task(void *arg);

/* =========================================================================
 *  Start
 * ========================================================================= */

static bool start_tasks(void)
{
    ESP_LOGI(TAG_MAIN, "Internal RAM before tasks: %u B (largest block %u B)",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));

    // feed/detect: stack in internal RAM (real-time audio processing).
    // send/play:   stack in PSRAM to save internal RAM.
    // send BEFORE detect – fetch_task notifies send_task_handle.
    xTaskCreatePinnedToCoreWithCaps(&send_task, "send", 6 * 1024, NULL, 4,
                                    &send_task_handle, 1, MALLOC_CAP_SPIRAM);
    xTaskCreatePinnedToCore(&feed_task,  "feed",   8 * 1024, afe_data, 5, &feed_task_handle,  0);
    xTaskCreatePinnedToCore(&fetch_task, "detect", 4 * 1024, afe_data, 5, &fetch_task_handle, 1);
    xTaskCreatePinnedToCoreWithCaps(&play_task, "play", 4 * 1024, NULL, 6,
                                    &play_task_handle, 0, MALLOC_CAP_SPIRAM);

    // handle == NULL -> task was not created (usually no RAM for its stack)
    bool ok = true;
    if (!send_task_handle)  { ESP_LOGE(TAG_MAIN, "Failed to create task: send");   ok = false; }
    if (!feed_task_handle)  { ESP_LOGE(TAG_MAIN, "Failed to create task: feed");   ok = false; }
    if (!fetch_task_handle) { ESP_LOGE(TAG_MAIN, "Failed to create task: detect"); ok = false; }
    if (!play_task_handle)  { ESP_LOGE(TAG_MAIN, "Failed to create task: play");   ok = false; }
    return ok;
}

static unsigned stack_free(TaskHandle_t handle)
{
    return handle ? (unsigned)uxTaskGetStackHighWaterMark(handle) : 0;
}

static void log_stats(void)
{
    ESP_LOGI(TAG_MAIN, "RAM internal: %u B (min %u B) | PSRAM: %u B | free buffer: mic %u B, play %u B",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
             (unsigned)xRingbufferGetCurFreeSize(rb_handle),
             (unsigned)xRingbufferGetCurFreeSize(play_rb_handle));

    ESP_LOGI(TAG_MAIN, "Free stack [B]: feed %u | detect %u | send %u | play %u",
             stack_free(feed_task_handle), stack_free(fetch_task_handle),
             stack_free(send_task_handle), stack_free(play_task_handle));
}

void app_main(void)
{
    nvs_init();
    led_init();         // LEDs first – boot animation while connecting to Wi-Fi
    led_task_start();
    wifi_init();
    mk_init();
    afe_init();
    spk_init();         // BEFORE ws_init – the WS handler may receive audio right away
    rb_init();
    ws_init();

    // Debug logs (ESP_LOGD) require in menuconfig:
    // Component config -> Log -> Maximum log verbosity = Debug
    // esp_log_level_set(TAG_FETCH, ESP_LOG_DEBUG);    // VAD state changes
    // esp_log_level_set(TAG_FEED,  ESP_LOG_DEBUG);    // mic level every 1 s
    // esp_log_level_set("led",     ESP_LOG_DEBUG);    // LED state changes

    if (start_tasks()) {
        ESP_LOGI(TAG_MAIN, "Ready – say your wake word");
    }
    else {
        ESP_LOGE(TAG_MAIN, "Not all tasks started – internal RAM left: %u B",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    }

#if STATS_INTERVAL_MS > 0
    // app_main does not have to return – used for periodic stats
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(STATS_INTERVAL_MS));
        log_stats();
    }
#endif
}

/* =========================================================================
 *  feed: I2S microphones -> AFE
 * ========================================================================= */

static inline int16_t to_i16(int32_t raw)
{
    int32_t v = raw >> AUDIO_SHIFT;
    if (v > INT16_MAX) return INT16_MAX;
    if (v < INT16_MIN) return INT16_MIN;
    return (int16_t)v;
}

static void feed_task(void *arg)
{
    esp_afe_sr_data_t *afe = arg;

    const int chunk        = afe_handle->get_feed_chunksize(afe);
    const int channels     = afe_handle->get_feed_channel_num(afe);
    const size_t raw_bytes = chunk * 2 * sizeof(int32_t);      // 2 mics, 32-bit slots

    // ~14 KB of buffers in PSRAM – internal RAM is kept for stacks, Wi-Fi and DMA
    int16_t *buff = heap_caps_malloc(chunk * channels * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    int32_t *raw  = heap_caps_malloc(raw_bytes, MALLOC_CAP_SPIRAM);

    if (!buff || !raw) {
        ESP_LOGE(TAG_FEED, "No memory for audio buffers");
        free(buff);
        free(raw);
        feed_task_handle = NULL;
        vTaskDelete(NULL);
    }

    const int chunks_per_sec = SAMPLE_RATE / chunk;
    unsigned i2s_errors = 0;
    int peak = 0;               // peak over the last second – for the log
    int peak_chunks = 0;

    while (true) {
        size_t bytes_read = 0;
        esp_err_t err = i2s_channel_read(mk_handle, raw, raw_bytes, &bytes_read, portMAX_DELAY);

        if (err != ESP_OK || bytes_read != raw_bytes) {
            if (++i2s_errors % 100 == 1) {
                ESP_LOGW(TAG_FEED, "I2S read error: %s, %u/%u B (total %u)",
                         esp_err_to_name(err), (unsigned)bytes_read, (unsigned)raw_bytes, i2s_errors);
            }
            continue;
        }

        int chunk_peak = 0;     // peak in this chunk – for the LED animation
        for (int i = 0; i < chunk; i++) {
            int16_t left = to_i16(raw[i * 2]);
            buff[i * channels + 0] = left;                          // mic L
            buff[i * channels + 1] = to_i16(raw[i * 2 + 1]);        // mic R
            if (channels > 2) {
                buff[i * channels + 2] = 0;                         // speaker reference (no AEC)
            }

            int a = left < 0 ? -left : left;
            if (a > chunk_peak) {
                chunk_peak = a;
            }
        }
        if (chunk_peak > peak) {
            peak = chunk_peak;
        }

        afe_handle->feed(afe, buff);
        led_set_mic_level(chunk_peak);

        if (++peak_chunks >= chunks_per_sec) {
            ESP_LOGD(TAG_FEED, "Mic peak L: %d (%d%% of scale)", peak, peak * 100 / 32767);
            peak = 0;
            peak_chunks = 0;
        }
    }
}

/* =========================================================================
 *  detect: AFE -> wake word + VAD -> record buffer
 * ========================================================================= */

static void fetch_task(void *arg)
{
    esp_afe_sr_data_t *afe = arg;

    const int frame_ms = afe_handle->get_fetch_chunksize(afe) * 1000 / SAMPLE_RATE;

    bool listening = false;
    int silence_frames = 0;
    int frames = 0;
    unsigned dropped = 0;
    vad_state_t last_vad = VAD_SILENCE;

    while (true) {
        afe_fetch_result_t *res = afe_handle->fetch(afe);
        if (!res || res->ret_value == ESP_FAIL) {
            ESP_LOGE(TAG_FETCH, "fetch() returned error – ending task");
            break;
        }

        // ---- wake word ----
        if (res->wakeup_state == WAKENET_DETECTED) {
            if (speaker_playing) {          // barge-in: interrupt Hestia
                ESP_LOGI(TAG_FETCH, "Wake word during playback – interrupting");
                play_abort = true;
            }
            if (!listening) {
                ESP_LOGI(TAG_FETCH, "Wake word – listening");
                frames = 0;
                led_set_state(LED_LISTENING);
#if WAKE_SOUND
                play_wake_sound = true;
#endif
            }
            listening = true;
            silence_frames = 0;
        }

        if (!listening) {
            continue;
        }

        // ---- end of command after silence ----
        if (res->vad_state != last_vad) {
            ESP_LOGD(TAG_FETCH, "VAD: %s", res->vad_state == VAD_SPEECH ? "speech" : "silence");
            last_vad = res->vad_state;
        }

        if (res->vad_state == VAD_SPEECH) {
            silence_frames = 0;
        }
        else if (++silence_frames > MAX_SILENCE_FRAMES) {
            listening = false;
            ESP_LOGI(TAG_FETCH, "Command end: %d frames (%d ms)", frames, frames * frame_ms);
            // no server, nothing to wait for – error right away instead of 30 s of rainbow
            led_set_state(esp_websocket_client_is_connected(ws_handle) ? LED_THINKING : LED_ERROR);
            xTaskNotifyGive(send_task_handle);
            continue;
        }

        // ---- recording ----
        if (xRingbufferSend(rb_handle, res->data, res->data_size, pdMS_TO_TICKS(20)) == pdTRUE) {
            frames++;
        }
        else if (++dropped % 50 == 1) {
            ESP_LOGW(TAG_FETCH, "Record buffer full – %u frames lost in total", dropped);
        }
    }

    fetch_task_handle = NULL;
    vTaskDelete(NULL);
}

/* =========================================================================
 *  send: record buffer -> server
 * ========================================================================= */

static bool   s_streaming = false;
static bool   s_offline_warned = false;
static size_t s_sent_bytes = 0;

static void send_chunk(void *item, size_t size)
{
    if (esp_websocket_client_is_connected(ws_handle)) {
        s_offline_warned = false;

        if (!s_streaming) {
            if (esp_websocket_client_send_text(ws_handle, "START", 5, WS_TIMEOUT) < 0) {
                ESP_LOGW(TAG_SEND, "Failed to send START");
            }
            s_streaming = true;
            s_sent_bytes = 0;
            ESP_LOGI(TAG_SEND, "START");
        }

        if (esp_websocket_client_send_bin(ws_handle, (const char *)item, size, WS_TIMEOUT) < 0) {
            ESP_LOGW(TAG_SEND, "Failed to send %u B of audio", (unsigned)size);
        }
        else {
            s_sent_bytes += size;
        }
    }
    else if (!s_offline_warned) {
        ESP_LOGW(TAG_SEND, "No connection to server – audio dropped");
        s_offline_warned = true;
    }

    vRingbufferReturnItem(rb_handle, item);
}

static void end_stream(void)
{
    if (!s_streaming) {
        return;
    }

    if (esp_websocket_client_is_connected(ws_handle)) {
        esp_websocket_client_send_text(ws_handle, "END", 3, WS_TIMEOUT);
    }

    ESP_LOGI(TAG_SEND, "END – sent %u B (%u ms of audio)",
             (unsigned)s_sent_bytes, (unsigned)(s_sent_bytes / (SAMPLE_RATE * 2 / 1000)));
    s_streaming = false;
}

static void send_task(void *arg)
{
    size_t size;
    void *item;

    while (true) {
        item = xRingbufferReceive(rb_handle, &size, pdMS_TO_TICKS(50));
        if (item != NULL) {
            send_chunk(item, size);
        }

        // end of command: send the rest of the buffer and END
        if (ulTaskNotifyTake(pdTRUE, 0) > 0) {
            while ((item = xRingbufferReceive(rb_handle, &size, 0)) != NULL) {
                send_chunk(item, size);
            }
            end_stream();
        }
    }
}

/* =========================================================================
 *  play: playback buffer -> speaker
 * ========================================================================= */

static const int16_t silence[256] = { 0 };     // appended at the end so the amplifier doesn't pop

static int16_t *wake_sound = NULL;
static size_t   wake_sound_bytes = 0;

static size_t   played_bytes = 0;

/* High-pass filter for speech (2nd-order Butterworth biquad, RBJ cookbook).
 * A small speaker can't reproduce bass anyway – it only makes the cone move too far,
 * which sounds like buzzing/rattling. Cutting it keeps speech clear and clean. */
typedef struct {
    float b0, b1, b2, a1, a2;       // coefficients (normalised by a0)
    float x1, x2, y1, y2;           // state: previous inputs and outputs
} biquad_t;

static biquad_t highpass;

static void highpass_init(void)
{
    if (SPK_HIGHPASS_HZ <= 0) {
        return;
    }
    const float w0    = 2.0f * (float)M_PI * SPK_HIGHPASS_HZ / SPK_SAMPLE_RATE;
    const float cw    = cosf(w0);
    const float alpha = sinf(w0) / (2.0f * 0.7071f);         // Q = 1/sqrt(2) -> Butterworth
    const float a0    = 1.0f + alpha;

    highpass.b0 =  (1.0f + cw) / 2.0f / a0;
    highpass.b1 = -(1.0f + cw) / a0;
    highpass.b2 =  highpass.b0;
    highpass.a1 = -2.0f * cw / a0;
    highpass.a2 =  (1.0f - alpha) / a0;
}

// Clears the filter state – called at the end of every answer so the next one starts clean
static void highpass_reset(void)
{
    highpass.x1 = highpass.x2 = highpass.y1 = highpass.y2 = 0.0f;
}

static inline float highpass_process(float x)
{
    biquad_t *f = &highpass;
    float y = f->b0 * x + f->b1 * f->x1 + f->b2 * f->x2 - f->a1 * f->y1 - f->a2 * f->y2;
    f->x2 = f->x1;
    f->x1 = x;
    f->y2 = f->y1;
    f->y1 = y;
    return y;
}

// One speech sample: high-pass -> volume -> clamp to int16
static inline int16_t process_sample(int16_t in)
{
    float v = in;
    if (SPK_HIGHPASS_HZ > 0) {
        v = highpass_process(v);
    }
    v = v * SPK_VOLUME / 100.0f;

    if (v > INT16_MAX) return INT16_MAX;
    if (v < INT16_MIN) return INT16_MIN;
    return (int16_t)v;
}

static unsigned bytes_to_ms(size_t bytes)
{
    return (unsigned)(bytes * 1000 / (SPK_SAMPLE_RATE * 2));
}

static void spk_write(const void *data, size_t len)
{
    size_t written;
    esp_err_t err = i2s_channel_write(spk_handle, data, len, &written, portMAX_DELAY);
    if (err != ESP_OK) {
        ESP_LOGW(TAG_PLAY, "I2S write error: %s", esp_err_to_name(err));
    }
}

/* Wake sound: two short rising tones (880 Hz -> 1320 Hz) with a soft fade-in
 * and fade-out so there is no click. Generated once, kept in PSRAM. */
static void wake_sound_init(void)
{
    const int   tone_ms   = 70;
    const int   gap_ms    = 15;
    const int   fade_ms   = 8;
    const float freqs[2]  = { 880.0f, 1320.0f };
    const float amplitude = 6000.0f * SPK_VOLUME / 100;

    const int tone_n = SPK_SAMPLE_RATE * tone_ms / 1000;
    const int gap_n  = SPK_SAMPLE_RATE * gap_ms / 1000;
    const int fade_n = SPK_SAMPLE_RATE * fade_ms / 1000;
    const int total  = 2 * tone_n + gap_n;

    wake_sound = heap_caps_calloc(total, sizeof(int16_t), MALLOC_CAP_SPIRAM);
    if (wake_sound == NULL) {
        ESP_LOGW(TAG_PLAY, "No memory for wake sound – disabled");
        return;
    }

    for (int t = 0; t < 2; t++) {
        int16_t *out = wake_sound + t * (tone_n + gap_n);
        for (int i = 0; i < tone_n; i++) {
            float env = 1.0f;
            if (i < fade_n) {
                env = (float)i / fade_n;
            }
            else if (i > tone_n - fade_n) {
                env = (float)(tone_n - i) / fade_n;
            }
            out[i] = (int16_t)(amplitude * env *
                               sinf(2.0f * (float)M_PI * freqs[t] * i / SPK_SAMPLE_RATE));
        }
    }
    wake_sound_bytes = total * sizeof(int16_t);
}

// Barge-in: drop the buffer without playing it and turn the amplifier off
static void play_handle_abort(void)
{
    speaker_playing = false;        // WS handler stops accepting audio

    size_t len, dropped = 0;
    void *item;
    while ((item = xRingbufferReceive(play_rb_handle, &len, 0)) != NULL) {
        vRingbufferReturnItem(play_rb_handle, item);
        dropped += len;
    }
    spk_write(silence, sizeof(silence));
    gpio_set_level(SPK_SD_GPIO, 0);

    ESP_LOGI(TAG_PLAY, "Playback interrupted after %u ms, %u B dropped",
             bytes_to_ms(played_bytes), (unsigned)dropped);

    played_bytes = 0;
    play_end = false;
    play_abort = false;
    highpass_reset();
}

static void play_handle_wake_sound(void)
{
    play_wake_sound = false;
    if (wake_sound == NULL || speaker_playing) {
        return;
    }

    gpio_set_level(SPK_SD_GPIO, 1);
    spk_write(wake_sound, wake_sound_bytes);
    spk_write(silence, sizeof(silence));
    if (!speaker_playing) {             // PLAY_START may have arrived meanwhile
        gpio_set_level(SPK_SD_GPIO, 0);
    }
}

// One chunk of speech: volume, level for the LEDs, write to I2S
static void play_chunk(uint8_t *buf, size_t len)
{
    int16_t *s = (int16_t *)buf;
    int chunk_peak = 0;

    for (size_t i = 0; i < len / 2; i++) {
        s[i] = process_sample(s[i]);
        int a = s[i] < 0 ? -s[i] : s[i];
        if (a > chunk_peak) {
            chunk_peak = a;
        }
    }
    led_set_spk_level(chunk_peak);

    spk_write(buf, len);
    played_bytes += len;
}

// Buffer empty and the server is done -> trailing silence, amplifier off
static void play_handle_finish(void)
{
    spk_write(silence, sizeof(silence));
    gpio_set_level(SPK_SD_GPIO, 0);

    ESP_LOGI(TAG_PLAY, "Playback finished: %u B (%u ms)", (unsigned)played_bytes, bytes_to_ms(played_bytes));

    played_bytes = 0;
    play_end = false;
    speaker_playing = false;
    highpass_reset();
    led_set_spk_level(0);
    led_finish_state(LED_SPEAKING);     // don't turn off if we are already listening (barge-in)
}

static void play_task(void *arg)
{
    wake_sound_init();
    highpass_init();

    while (true) {
        if (play_abort) {
            play_handle_abort();
            continue;
        }

        if (play_wake_sound) {          // after a possible barge-in
            play_handle_wake_sound();
            continue;
        }

        size_t len = 0;
        uint8_t *buf = xRingbufferReceiveUpTo(play_rb_handle, &len, pdMS_TO_TICKS(20), 2048);

        if (buf != NULL) {
            play_chunk(buf, len);
            vRingbufferReturnItem(play_rb_handle, buf);
        }
        else if (speaker_playing && play_end) {
            play_handle_finish();
        }
    }
}