#ifndef HANDLERS_H
#define HANDLERS_H

/* =========================================================================
 *  Shared application state + Wi-Fi and WebSocket event handlers
 * ========================================================================= */

#include <stdbool.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "freertos/ringbuf.h"

#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "esp_wifi.h"
#include "esp_websocket_client.h"
#include "led_strip.h"

#include "esp_afe_sr_iface.h"
#include "esp_afe_config.h"
#include "esp_afe_sr_models.h"

/* ---- Wi-Fi ---- */
extern EventGroupHandle_t s_wifi_events;

/* ---- Audio input (microphones + AFE) ---- */
extern i2s_chan_handle_t mk_handle;
extern const esp_afe_sr_iface_t *afe_handle;
extern esp_afe_sr_data_t *afe_data;
extern RingbufHandle_t rb_handle;               // recording: fetch_task -> send_task

/* ---- Server ---- */
extern esp_websocket_client_handle_t ws_handle;
extern TaskHandle_t send_task_handle;

/* ---- LED ---- */
extern led_strip_handle_t led_strip;

/* ---- Speaker ---- */
extern i2s_chan_handle_t spk_handle;
extern RingbufHandle_t play_rb_handle;          // playback: WS handler -> play_task
extern volatile bool speaker_playing;           // playback in progress (from PLAY_START until the buffer is empty)
extern volatile bool play_end;                  // server sent PLAY_END
extern volatile bool play_abort;                // barge-in: drop the buffer and go silent

/* ---- Handlers ---- */
void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data);
void ws_event_handler(void *handler_args, esp_event_base_t base, int32_t event_id, void *event_data);

#endif /* HANDLERS_H */