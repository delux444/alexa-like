#pragma once

#include <stdbool.h>

#include "freertos/FreeRTOS.h"
#include "freertos/ringbuf.h"

#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_wifi.h"
#include "esp_websocket_client.h"
#include "led_strip.h"

#include "esp_afe_sr_iface.h"
#include "esp_afe_config.h"
#include "esp_afe_sr_models.h"

#define CHECK_MEM(x) ESP_ERROR_CHECK((x) ? ESP_OK : ESP_ERR_NO_MEM)

extern led_strip_handle_t led_strip;
extern esp_websocket_client_handle_t ws_handle;

extern i2s_chan_handle_t mk_handle;
extern const esp_afe_sr_iface_t *afe_handle;
extern esp_afe_sr_data_t *afe_data;
extern RingbufHandle_t rb_handle;

extern i2s_chan_handle_t spk_handle;
extern RingbufHandle_t play_rb_handle;
extern volatile bool speaker_playing;
extern volatile bool play_end;
extern volatile bool play_abort;

void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data);
void ws_event_handler(void *arg, esp_event_base_t base, int32_t id, void *event_data);