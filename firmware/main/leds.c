#include "leds.h"
#include "handlers.h"
#include "config.h"

#include "freertos/idf_additions.h"

typedef struct {
    uint8_t r, g, b;
    uint32_t blink_ms;
    uint32_t timeout_ms;
    led_state_t next;
} led_effect_t;

static const led_effect_t effects[] = {
    [LED_BOOT]      = { 20, 20, 20, 1000,     0, LED_IDLE },
    [LED_NO_SERVER] = { 40, 10,  0, 2000,     0, LED_IDLE },
    [LED_IDLE]      = {  0,  0,  0,    0,     0, LED_IDLE },
    [LED_LISTENING] = {  0, 10, 40,    0,     0, LED_IDLE },
    [LED_THINKING]  = { 25,  0, 40,  400, 30000, LED_ERROR },
    [LED_SPEAKING]  = {  0, 40, 32,    0,     0, LED_IDLE },
    [LED_OK]        = {  0, 40,  0,  300,   600, LED_IDLE },
    [LED_EMPTY]     = { 40, 10,  0,    0,   500, LED_IDLE },
    [LED_ERROR]     = { 40,  0,  0,  500,  1500, LED_IDLE },
};

static volatile led_state_t s_state = LED_BOOT;
static volatile TickType_t s_since = 0;

void led_set_state(led_state_t state)
{
    if (state != s_state) {
        s_since = xTaskGetTickCount();
        s_state = state;
    }
}

void led_finish_state(led_state_t expected)
{
    if (s_state == expected) {
        led_set_state(LED_IDLE);
    }
}

static void led_task(void *arg)
{
    while (true) {
        led_state_t state = s_state;
        const led_effect_t *e = &effects[state];
        uint32_t t = pdTICKS_TO_MS(xTaskGetTickCount() - s_since);

        if (e->timeout_ms && t >= e->timeout_ms && s_state == state) {
            led_set_state(e->next);
            continue;
        }

        bool on = !e->blink_ms || t % e->blink_ms < e->blink_ms / 2;
        for (int i = 0; i < LED_COUNT; i++) {
            led_strip_set_pixel(led_strip, i, on * e->r, on * e->g, on * e->b);
        }
        led_strip_refresh(led_strip);
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

void led_task_start(void)
{
    CHECK_MEM(xTaskCreatePinnedToCoreWithCaps(led_task, "led", 3 * 1024, NULL, 3, NULL, 1, MALLOC_CAP_SPIRAM) == pdPASS);
}