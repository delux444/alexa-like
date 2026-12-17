#include "handlers.h"
#include "config.h"
#include "leds.h"

#include <string.h>

led_strip_handle_t led_strip;
esp_websocket_client_handle_t ws_handle;

i2s_chan_handle_t mk_handle;
const esp_afe_sr_iface_t *afe_handle;
esp_afe_sr_data_t *afe_data;
RingbufHandle_t rb_handle;

i2s_chan_handle_t spk_handle;
RingbufHandle_t play_rb_handle;
volatile bool speaker_playing;
volatile bool play_end;
volatile bool play_abort;

void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    esp_wifi_connect();
}

static bool is_message(const esp_websocket_event_data_t *data, const char *name)
{
    int len = strlen(name);
    return data->data_len >= len && memcmp(data->data_ptr, name, len) == 0;
}

static void handle_text(const esp_websocket_event_data_t *data)
{
    if (is_message(data, "PLAY_START")) {
        gpio_set_level(SPK_SD_GPIO, 1);
        play_end = false;
        play_abort = false;
        speaker_playing = true;
        led_set_state(LED_SPEAKING);
    }
    else if (is_message(data, "PLAY_END")) play_end = true;
    else if (is_message(data, "DONE"))     led_set_state(LED_OK);
    else if (is_message(data, "EMPTY"))    led_set_state(LED_EMPTY);
    else if (is_message(data, "ERROR"))    led_set_state(LED_ERROR);
}

void ws_event_handler(void *arg, esp_event_base_t base, int32_t id, void *event_data)
{
    esp_websocket_event_data_t *data = event_data;

    if (id == WEBSOCKET_EVENT_CONNECTED) {
        led_set_state(LED_IDLE);
    }
    else if (id == WEBSOCKET_EVENT_DISCONNECTED) {
        led_set_state(LED_NO_SERVER);
        play_end = true;
    }
    else if (id == WEBSOCKET_EVENT_DATA) {
        if (data->op_code == 0x1) {
            handle_text(data);
        }
        else if (data->op_code <= 0x2 && speaker_playing && data->data_len > 0) {
            xRingbufferSend(play_rb_handle, data->data_ptr, data->data_len, pdMS_TO_TICKS(50));
        }
    }
}