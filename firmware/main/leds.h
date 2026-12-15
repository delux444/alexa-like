#ifndef LEDS_H
#define LEDS_H

/* =========================================================================
 *  LED ring animations
 *
 *  A single task (led) is the only writer to the strip. The rest of the
 *  program only changes the state via led_set_state() – it never blocks.
 * ========================================================================= */

typedef enum {
    LED_BOOT,           // boot / connecting to Wi-Fi        – white breathing
    LED_NO_SERVER,      // no connection to the server      – orange blink every 2 s
    LED_IDLE,           // idle                              – off
    LED_LISTENING,      // after the wake word              – blue, brightness = user's voice
    LED_THINKING,       // waiting for the server's answer  – rainbow
    LED_SPEAKING,       // playing the answer               – turquoise, brightness = Hestia's voice
    LED_OK,             // command done                     – 2 green flashes    -> IDLE
    LED_EMPTY,          // nothing heard                    – orange flash       -> IDLE
    LED_ERROR,          // error / timeout                  – 3 red blinks       -> IDLE
} led_state_t;

// Starts the animation task (after led_init).
void led_task_start(void);

// Changes the state – may be called from any task or handler.
void led_set_state(led_state_t state);

// Switches to IDLE only if the current state is 'expected'
// (e.g. end of speaking doesn't turn the LEDs off if listening has started meanwhile).
void led_finish_state(led_state_t expected);

led_state_t led_get_state(void);

// Voice level (sample peak 0..32767) for the listening and speaking animations.
void led_set_mic_level(int peak);
void led_set_spk_level(int peak);

#endif /* LEDS_H */