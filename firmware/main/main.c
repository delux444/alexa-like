#include "inits.h"
#include "handlers.h"
#include "config.h"
#include "leds.h"

#include <math.h>

#include "freertos/idf_additions.h"

#include "esp_log.h"
#include "esp_system.h"

static TaskHandle_t send_task_handle;
static volatile bool play_wake_sound;

static int16_t clamp16(float v)
{
    return v > INT16_MAX ? INT16_MAX : v < INT16_MIN ? INT16_MIN : (int16_t)v;
}

static void feed_task(void *arg)
{
    const int chunk = afe_handle->get_feed_chunksize(afe_data);
    const int channels = afe_handle->get_feed_channel_num(afe_data);
    const size_t raw_bytes = chunk * 2 * sizeof(int32_t);
    int16_t *buff = heap_caps_calloc(chunk * channels, sizeof(int16_t), MALLOC_CAP_SPIRAM);
    int32_t *raw = heap_caps_malloc(raw_bytes, MALLOC_CAP_SPIRAM);
    CHECK_MEM(buff && raw);

    while (true) {
        size_t bytes_read = 0;
        if (i2s_channel_read(mk_handle, raw, raw_bytes, &bytes_read, portMAX_DELAY) != ESP_OK || bytes_read != raw_bytes) {
            continue;
        }
        for (int i = 0; i < chunk; i++) {
            buff[i * channels]     = clamp16(raw[i * 2] >> AUDIO_SHIFT);
            buff[i * channels + 1] = clamp16(raw[i * 2 + 1] >> AUDIO_SHIFT);
        }
        afe_handle->feed(afe_data, buff);
    }
}

static void fetch_task(void *arg)
{
    bool listening = false;
    int silence_frames = 0;
    afe_fetch_result_t *res;

    while ((res = afe_handle->fetch(afe_data)) && res->ret_value != ESP_FAIL) {
        if (res->wakeup_state == WAKENET_DETECTED) {
            if (speaker_playing) {
                play_abort = true;
            }
            if (!listening) {
                led_set_state(LED_LISTENING);
                play_wake_sound = WAKE_SOUND;
            }
            listening = true;
            silence_frames = 0;
        }
        if (!listening) {
            continue;
        }

        silence_frames = res->vad_state == VAD_SPEECH ? 0 : silence_frames + 1;
        if (silence_frames > MAX_SILENCE_FRAMES) {
            listening = false;
            led_set_state(esp_websocket_client_is_connected(ws_handle) ? LED_THINKING : LED_ERROR);
            xTaskNotifyGive(send_task_handle);
            continue;
        }
        xRingbufferSend(rb_handle, res->data, res->data_size, pdMS_TO_TICKS(20));
    }
    vTaskDelete(NULL);
}

static void send_task(void *arg)
{
    bool streaming = false;

    while (true) {
        bool command_end = ulTaskNotifyTake(pdTRUE, 0) > 0;
        size_t size;
        void *item;

        while ((item = xRingbufferReceive(rb_handle, &size, command_end ? 0 : pdMS_TO_TICKS(50)))) {
            if (esp_websocket_client_is_connected(ws_handle)) {
                if (!streaming) {
                    esp_websocket_client_send_text(ws_handle, "START", 5, WS_TIMEOUT);
                    streaming = true;
                }
                esp_websocket_client_send_bin(ws_handle, item, size, WS_TIMEOUT);
            }
            vRingbufferReturnItem(rb_handle, item);
            if (!command_end) {
                break;
            }
        }

        if (command_end && streaming) {
            if (esp_websocket_client_is_connected(ws_handle)) {
                esp_websocket_client_send_text(ws_handle, "END", 3, WS_TIMEOUT);
            }
            streaming = false;
        }
    }
}

static void spk_write(const void *data, size_t len)
{
    size_t written;
    i2s_channel_write(spk_handle, data, len, &written, portMAX_DELAY);
}

static void spk_mute(void)
{
    static const int16_t silence[256];
    spk_write(silence, sizeof(silence));
    if (!speaker_playing) {
        gpio_set_level(SPK_SD_GPIO, 0);
    }
}

#define TONE_N (SPK_SAMPLE_RATE * 70 / 1000)
#define STEP_N (SPK_SAMPLE_RATE * 85 / 1000)
#define FADE_N (SPK_SAMPLE_RATE * 8 / 1000)

static int16_t *wake_sound_create(void)
{
    int16_t *sound = heap_caps_calloc(2 * STEP_N, sizeof(int16_t), MALLOC_CAP_SPIRAM);
    CHECK_MEM(sound);
    for (int i = 0; i < 2 * STEP_N; i++) {
        int n = i % STEP_N;
        if (n < TONE_N) {
            float freq = i < STEP_N ? 880 : 1320;
            float fade = fminf(1, fminf(n, TONE_N - n) / FADE_N);
            sound[i] = 60 * SPK_VOLUME * fade * sinf(2 * (float)M_PI * freq * n / SPK_SAMPLE_RATE);
        }
    }
    return sound;
}

static void play_stop(void)
{
    size_t len;
    void *item;

    speaker_playing = false;
    play_end = false;
    play_abort = false;
    while ((item = xRingbufferReceive(play_rb_handle, &len, 0))) {
        vRingbufferReturnItem(play_rb_handle, item);
    }
    spk_mute();
    led_finish_state(LED_SPEAKING);
}

static void play_task(void *arg)
{
    const int16_t *wake_sound = wake_sound_create();

    while (true) {
        if (play_abort) {
            play_stop();
        }
        if (play_wake_sound) {
            play_wake_sound = false;
            gpio_set_level(SPK_SD_GPIO, 1);
            spk_write(wake_sound, 2 * STEP_N * sizeof(int16_t));
            spk_mute();
        }

        size_t len;
        int16_t *buf = xRingbufferReceiveUpTo(play_rb_handle, &len, pdMS_TO_TICKS(20), 2048);
        if (buf) {
            for (int i = 0; i < len / 2; i++) {
                buf[i] = buf[i] * SPK_VOLUME / 100;
            }
            spk_write(buf, len);
            vRingbufferReturnItem(play_rb_handle, buf);
        }
        else if (speaker_playing && play_end) {
            play_stop();
        }
    }
}

void app_main(void)
{
    led_init();
    led_task_start();
    wifi_init();
    reset_button_init();
    ws_init();
    mk_init();
    afe_init();
    spk_init();
    rb_init();

    CHECK_MEM(xTaskCreatePinnedToCoreWithCaps(send_task, "send", 6 * 1024, NULL, 4, &send_task_handle, 1, MALLOC_CAP_SPIRAM) == pdPASS);
    CHECK_MEM(xTaskCreatePinnedToCore(feed_task, "feed", 8 * 1024, NULL, 5, NULL, 0) == pdPASS);
    CHECK_MEM(xTaskCreatePinnedToCore(fetch_task, "detect", 4 * 1024, NULL, 5, NULL, 1) == pdPASS);
    CHECK_MEM(xTaskCreatePinnedToCoreWithCaps(play_task, "play", 4 * 1024, NULL, 6, NULL, 0, MALLOC_CAP_SPIRAM) == pdPASS);
}