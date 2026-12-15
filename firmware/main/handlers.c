#include "handlers.h"
#include "config.h"
#include "leds.h"

#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "esp_netif.h"

static const char *TAG_WIFI = "wifi";
static const char *TAG_WS   = "ws";
static const char *TAG_SPK  = "spk";

/* =========================================================================
 *  Shared application state (declared in handlers.h)
 * ========================================================================= */

EventGroupHandle_t s_wifi_events = NULL;

i2s_chan_handle_t mk_handle = NULL;
const esp_afe_sr_iface_t *afe_handle = NULL;
esp_afe_sr_data_t *afe_data = NULL;
RingbufHandle_t rb_handle = NULL;

esp_websocket_client_handle_t ws_handle = NULL;
TaskHandle_t send_task_handle = NULL;

led_strip_handle_t led_strip = NULL;

i2s_chan_handle_t spk_handle = NULL;
RingbufHandle_t play_rb_handle = NULL;
volatile bool speaker_playing = false;
volatile bool play_end = false;
volatile bool play_abort = false;

/* =========================================================================
 *  Wi-Fi
 * ========================================================================= */

void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    }
    else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *e = data;
        ESP_LOGW(TAG_WIFI, "Disconnected (reason %d), reconnecting...", e->reason);
        xEventGroupClearBits(s_wifi_events, WIFI_CONNECTED_BIT);
        esp_wifi_connect();
    }
    else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = data;
        ESP_LOGI(TAG_WIFI, "Connected, IP: " IPSTR, IP2STR(&e->ip_info.ip));
        xEventGroupSetBits(s_wifi_events, WIFI_CONNECTED_BIT);
    }
}

/* =========================================================================
 *  WebSocket – messages from the server
 * ========================================================================= */

static void on_play_start(const char *msg)
{
    int rate = atoi(msg + strlen("PLAY_START"));
    if (rate != SPK_SAMPLE_RATE) {
        ESP_LOGW(TAG_SPK, "Server rate %d Hz != speaker %d Hz", rate, SPK_SAMPLE_RATE);
    }

    gpio_set_level(SPK_SD_GPIO, 1);     // enable the amplifier
    play_end = false;
    play_abort = false;
    speaker_playing = true;
    led_set_state(LED_SPEAKING);

    ESP_LOGI(TAG_SPK, "Playback start (%d Hz)", rate);
}

// Text: PLAY_START <rate> / PLAY_END / DONE / EMPTY / ERROR <reason> / other (log only)
static void handle_text(const char *ptr, int len)
{
    char msg[32];
    int n = len < (int)sizeof(msg) - 1 ? len : (int)sizeof(msg) - 1;
    memcpy(msg, ptr, n);
    msg[n] = '\0';

    if (strncmp(msg, "PLAY_START", 10) == 0) {
        on_play_start(msg);
    }
    else if (strcmp(msg, "PLAY_END") == 0) {
        play_end = true;
        ESP_LOGI(TAG_SPK, "PLAY_END received");
    }
    else if (strcmp(msg, "DONE") == 0) {
        ESP_LOGI(TAG_WS, "Server: command done");
        led_set_state(LED_OK);
    }
    else if (strcmp(msg, "EMPTY") == 0) {
        ESP_LOGI(TAG_WS, "Server: nothing recognized");
        led_set_state(LED_EMPTY);
    }
    else if (strncmp(msg, "ERROR", 5) == 0) {
        ESP_LOGW(TAG_WS, "Server: %s", msg);
        led_set_state(LED_ERROR);
    }
    else {
        ESP_LOGI(TAG_WS, "Server: %s", msg);
    }
}

// Audio -> playback buffer. Never block the WS task for more than 50 ms.
static void handle_audio(const char *ptr, int len)
{
    static unsigned dropped = 0;

    if (!speaker_playing || len <= 0) {
        return;
    }
    if (xRingbufferSend(play_rb_handle, ptr, len, pdMS_TO_TICKS(50)) != pdTRUE) {
        if (++dropped % 20 == 1) {
            ESP_LOGW(TAG_SPK, "Playback buffer full – dropped %u chunks total", dropped);
        }
    }
}

void ws_event_handler(void *handler_args, esp_event_base_t base, int32_t event_id, void *event_data)
{
    esp_websocket_event_data_t *data = event_data;

    switch (event_id) {
        case WEBSOCKET_EVENT_BEFORE_CONNECT:
            ESP_LOGI(TAG_WS, "Connecting to %s...", WS_URI);
            break;

        case WEBSOCKET_EVENT_CONNECTED:
            ESP_LOGI(TAG_WS, "Connected to server %s", WS_URI);
            led_set_state(LED_IDLE);
            break;

        case WEBSOCKET_EVENT_DISCONNECTED:
            ESP_LOGW(TAG_WS, "Disconnected from server");
            led_set_state(LED_NO_SERVER);
            if (speaker_playing) {
                play_end = true;        // PLAY_END will not arrive – play out the buffer and stop
            }
            break;

        case WEBSOCKET_EVENT_DATA:
            if (data->op_code == 0x1) {                                 // text
                handle_text(data->data_ptr, data->data_len);
            }
            else if (data->op_code == 0x2 || data->op_code == 0x0) {    // binary / continuation
                handle_audio(data->data_ptr, data->data_len);
            }
            break;

        case WEBSOCKET_EVENT_ERROR:
            ESP_LOGE(TAG_WS, "WebSocket connection error");
            break;

        default:
            break;
    }
}