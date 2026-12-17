#pragma once

typedef enum {
    LED_BOOT,
    LED_NO_SERVER,
    LED_IDLE,
    LED_LISTENING,
    LED_THINKING,
    LED_SPEAKING,
    LED_OK,
    LED_EMPTY,
    LED_ERROR,
} led_state_t;

void led_task_start(void);
void led_set_state(led_state_t state);
void led_finish_state(led_state_t expected);