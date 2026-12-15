#include "leds.h"
#include "handlers.h"
#include "config.h"

#include <math.h>
#include <stdint.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/idf_additions.h"

static const char *TAG_LED = "led";

/* ---- Animation settings ---- */
#define LED_FRAME_MS            20          // 50 frames/s
#define LED_MAX                 40          // maximum brightness (0-255)
#define THINKING_TIMEOUT_MS     30000       // no server answer -> error
#define MIC_FULL_SCALE          6000        // mic peak that gives full brightness
#define SPK_FULL_SCALE          8000        // speaker peak that gives full brightness

typedef struct { uint8_t r, g, b; } rgb_t;

static volatile led_state_t s_state = LED_BOOT;
static volatile TickType_t  s_state_since = 0;
static volatile int         s_mic_peak = 0;
static volatile int         s_spk_peak = 0;

static rgb_t frame[LEDS_ON_RING_COUNT];
static rgb_t last_frame[LEDS_ON_RING_COUNT];

/* =========================================================================
 *  API
 * ========================================================================= */

static const char *state_name(led_state_t s)
{
    switch (s) {
        case LED_BOOT:      return "boot";
        case LED_NO_SERVER: return "no_server";
        case LED_IDLE:      return "idle";
        case LED_LISTENING: return "listening";
        case LED_THINKING:  return "thinking";
        case LED_SPEAKING:  return "speaking";
        case LED_OK:        return "ok";
        case LED_EMPTY:     return "empty";
        case LED_ERROR:     return "error";
    }
    return "?";
}

void led_set_state(led_state_t state)
{
    if (state == s_state) {
        return;
    }
    ESP_LOGD(TAG_LED, "%s -> %s", state_name(s_state), state_name(state));
    s_state_since = xTaskGetTickCount();
    s_state = state;
}

void led_finish_state(led_state_t expected)
{
    if (s_state == expected) {
        led_set_state(LED_IDLE);
    }
}

led_state_t led_get_state(void)
{
    return s_state;
}

void led_set_mic_level(int peak) { s_mic_peak = peak; }
void led_set_spk_level(int peak) { s_spk_peak = peak; }

/* =========================================================================
 *  Frame drawing
 * ========================================================================= */

static void fill(uint8_t r, uint8_t g, uint8_t b)
{
    for (int i = 0; i < LEDS_ON_RING_COUNT; i++) {
        frame[i] = (rgb_t){ r, g, b };
    }
}

static float clamp01(float x)
{
    return x < 0.0f ? 0.0f : (x > 1.0f ? 1.0f : x);
}

// Smooth rainbow spread over the ring, rotating over time (~5 s per turn)
static void draw_rainbow(uint32_t t)
{
    static const uint8_t palette[][3] = {
        { 255,   0,   0 }, { 255, 200,   0 }, {   0, 255,   0 },
        {   0, 255, 255 }, {   0,   0, 255 }, { 255,   0, 255 },
    };
    const int pal_len = sizeof(palette) / sizeof(palette[0]);
    const int range   = pal_len * 256;
    const int phase   = (int)(t * 6 / LED_FRAME_MS) % range;

    for (int i = 0; i < LEDS_ON_RING_COUNT; i++) {
        int pos = (phase + i * range / LEDS_ON_RING_COUNT) % range;
        int k = pos / 256;          // current palette colour
        int f = pos % 256;          // progress to the next one (0-255)
        const uint8_t *a = palette[k];
        const uint8_t *b = palette[(k + 1) % pal_len];

        frame[i].r = (a[0] + ((b[0] - a[0]) * f) / 256) * LED_MAX / 255;
        frame[i].g = (a[1] + ((b[1] - a[1]) * f) / 256) * LED_MAX / 255;
        frame[i].b = (a[2] + ((b[2] - a[2]) * f) / 256) * LED_MAX / 255;
    }
}

// Draws a frame for the state. Returns the state to switch to (or the same one).
static led_state_t draw(led_state_t state, uint32_t t, float mic, float spk)
{
    fill(0, 0, 0);

    switch (state) {
        case LED_BOOT: {
            // white breathing, 2 s per cycle
            float x = 0.5f - 0.5f * cosf(2.0f * (float)M_PI * (t % 2000) / 2000.0f);
            uint8_t v = 2 + (uint8_t)(x * (LED_MAX / 2));
            fill(v, v, v);
            break;
        }

        case LED_NO_SERVER:
            // one orange LED for 150 ms every 2 s
            if (t % 2000 < 150) {
                frame[0] = (rgb_t){ LED_MAX, LED_MAX / 4, 0 };
            }
            break;

        case LED_IDLE:
            break;

        case LED_LISTENING: {
            uint8_t v = 8 + (uint8_t)(mic * (LED_MAX - 8));
            fill(0, v / 4, v);
            break;
        }

        case LED_THINKING:
            if (t > THINKING_TIMEOUT_MS) {
                ESP_LOGW(TAG_LED, "No answer from server for %d s", THINKING_TIMEOUT_MS / 1000);
                return LED_ERROR;
            }
            draw_rainbow(t);
            break;

        case LED_SPEAKING: {
            uint8_t v = 6 + (uint8_t)(spk * (LED_MAX - 6));
            fill(0, v, v * 4 / 5);
            break;
        }

        case LED_OK:
            // flash 0-150 ms, pause, flash 300-450 ms, done after 600 ms
            if (t >= 600) {
                return LED_IDLE;
            }
            if (t < 150 || (t >= 300 && t < 450)) {
                fill(0, LED_MAX, 0);
            }
            break;

        case LED_EMPTY: {
            // one fading orange flash, 500 ms
            if (t >= 500) {
                return LED_IDLE;
            }
            float x = 1.0f - t / 500.0f;
            fill((uint8_t)(LED_MAX * x), (uint8_t)(LED_MAX / 4 * x), 0);
            break;
        }

        case LED_ERROR:
            // 3 red blinks of 250 ms, 1.5 s in total
            if (t >= 1500) {
                return LED_IDLE;
            }
            if (t % 500 < 250) {
                fill(LED_MAX, 0, 0);
            }
            break;
    }
    return state;
}

/* =========================================================================
 *  Task
 * ========================================================================= */

static void led_task(void *arg)
{
    float mic = 0.0f, spk = 0.0f;       // smoothed levels 0..1

    while (true) {
        led_state_t state = s_state;
        uint32_t t = pdTICKS_TO_MS(xTaskGetTickCount() - s_state_since);

        // smoothing: fast attack, slower release
        float mic_target = clamp01((float)s_mic_peak / MIC_FULL_SCALE);
        float spk_target = clamp01((float)s_spk_peak / SPK_FULL_SCALE);
        mic += (mic_target > mic ? 0.5f : 0.15f) * (mic_target - mic);
        spk += (spk_target > spk ? 0.5f : 0.15f) * (spk_target - spk);

        led_state_t next = draw(state, t, mic, spk);
        if (next != state && s_state == state) {    // state may have changed meanwhile
            led_set_state(next);
        }

        // only changed frames are sent to the strip
        if (memcmp(frame, last_frame, sizeof(frame)) != 0) {
            for (int i = 0; i < LEDS_ON_RING_COUNT; i++) {
                led_strip_set_pixel(led_strip, i, frame[i].r, frame[i].g, frame[i].b);
            }
            led_strip_refresh(led_strip);
            memcpy(last_frame, frame, sizeof(frame));
        }

        vTaskDelay(pdMS_TO_TICKS(LED_FRAME_MS));
    }
}

void led_task_start(void)
{
    s_state_since = xTaskGetTickCount();
    memset(last_frame, 0xFF, sizeof(last_frame));      // force the first refresh

    TaskHandle_t handle = NULL;
    xTaskCreatePinnedToCoreWithCaps(&led_task, "led", 3 * 1024, NULL, 3, &handle, 1, MALLOC_CAP_SPIRAM);
    if (handle == NULL) {
        ESP_LOGE(TAG_LED, "Failed to create LED task");
    }
}