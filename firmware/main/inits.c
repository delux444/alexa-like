#include "inits.h"
#include "handlers.h"
#include "config.h"

#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "nvs_flash.h"

static const char *TAG = "init";

/* =========================================================================
 *  System
 * ========================================================================= */

void nvs_init(void)
{
    esp_err_t ret = nvs_flash_init();

    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS: erasing partition");
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }

    ESP_ERROR_CHECK(ret);
    ESP_LOGI(TAG, "NVS OK");
}

void led_init(void)
{
    led_strip_config_t strip_config = {
        .strip_gpio_num         = RING_LED_GPIO,
        .max_leds               = LEDS_ON_RING_COUNT,
        .led_model              = LED_MODEL_WS2812,
        .color_component_format = LED_STRIP_COLOR_COMPONENT_FMT_GRB,
    };

    led_strip_rmt_config_t rmt_config = {
        .clk_src            = RMT_CLK_SRC_DEFAULT,
        .resolution_hz      = 10 * 1000 * 1000,
        .mem_block_symbols  = 64,
        .flags = {
            .with_dma = true,
        },
    };

    ESP_ERROR_CHECK(led_strip_new_rmt_device(&strip_config, &rmt_config, &led_strip));
    ESP_ERROR_CHECK(led_strip_clear(led_strip));
    ESP_LOGI(TAG, "LED OK: %d LEDs on GPIO %d", LEDS_ON_RING_COUNT, RING_LED_GPIO);
}

/* =========================================================================
 *  Wi-Fi
 * ========================================================================= */

void wifi_init(void)
{
    s_wifi_events = xEventGroupCreate();

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL));

    wifi_config_t conf = {
        .sta = {
            .ssid     = WIFI_SSID,
            .password = WIFI_PASS,
        },
    };

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &conf));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));    // no radio sleep – continuous audio stream

    ESP_LOGI(TAG, "Connecting to Wi-Fi \"%s\"...", WIFI_SSID);
    xEventGroupWaitBits(s_wifi_events, WIFI_CONNECTED_BIT, pdFALSE, pdTRUE, portMAX_DELAY);
    ESP_LOGI(TAG, "Wi-Fi OK");
}

/* =========================================================================
 *  Audio input
 * ========================================================================= */

void mk_init(void)
{
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_AUTO, I2S_ROLE_MASTER);
    ESP_ERROR_CHECK(i2s_new_channel(&chan_cfg, NULL, &mk_handle));

    i2s_std_config_t std_cfg = {
        .clk_cfg  = I2S_STD_CLK_DEFAULT_CONFIG(SAMPLE_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = I2S_BCLK_GPIO,
            .ws   = I2S_WS_GPIO,
            .dout = I2S_GPIO_UNUSED,
            .din  = I2S_DIN_GPIO,
        },
    };

    ESP_ERROR_CHECK(i2s_channel_init_std_mode(mk_handle, &std_cfg));
    ESP_ERROR_CHECK(i2s_channel_enable(mk_handle));

    ESP_LOGI(TAG, "Mic I2S OK: %d Hz, BCLK=%d WS=%d DIN=%d",
             SAMPLE_RATE, I2S_BCLK_GPIO, I2S_WS_GPIO, I2S_DIN_GPIO);
}

void afe_init(void)
{
    srmodel_list_t *models = esp_srmodel_init("model");
    if (models == NULL) {
        ESP_LOGE(TAG, "No models found – check the 'model' partition");
        ESP_ERROR_CHECK(ESP_ERR_NOT_FOUND);
    }

    // "MMR" = mic L, mic R, speaker reference
    afe_config_t *afe_config = afe_config_init("MMR", models, AFE_TYPE_SR, AFE_MODE_HIGH_PERF);
    if (afe_config == NULL) {
        ESP_ERROR_CHECK(ESP_ERR_NO_MEM);
    }

    afe_handle = esp_afe_handle_from_config(afe_config);
    afe_data = afe_handle->create_from_config(afe_config);
    afe_config_free(afe_config);

    if (afe_data == NULL) {
        ESP_ERROR_CHECK(ESP_ERR_NO_MEM);
    }

    int fetch_chunk = afe_handle->get_fetch_chunksize(afe_data);
    ESP_LOGI(TAG, "AFE OK: feed %d samples x %d ch, fetch %d samples (%d ms)",
             afe_handle->get_feed_chunksize(afe_data),
             afe_handle->get_feed_channel_num(afe_data),
             fetch_chunk, fetch_chunk * 1000 / SAMPLE_RATE);
}

void rb_init(void)
{
    rb_handle = xRingbufferCreateWithCaps(RB_BUFFER_SIZE, RINGBUF_TYPE_NOSPLIT, MALLOC_CAP_SPIRAM);
    if (rb_handle == NULL) {
        ESP_ERROR_CHECK(ESP_ERR_NO_MEM);
    }
    ESP_LOGI(TAG, "Record buffer OK: %d B in PSRAM", RB_BUFFER_SIZE);
}

/* =========================================================================
 *  Speaker
 * ========================================================================= */

void spk_init(void)
{
    // ~SD_MODE: amplifier off until PLAY_START
    gpio_config_t sd_cfg = {
        .pin_bit_mask = 1ULL << SPK_SD_GPIO,
        .mode         = GPIO_MODE_OUTPUT,
    };
    ESP_ERROR_CHECK(gpio_config(&sd_cfg));
    gpio_set_level(SPK_SD_GPIO, 0);

    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_AUTO, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true;     // no data -> silence instead of repeating the old buffer
    ESP_ERROR_CHECK(i2s_new_channel(&chan_cfg, &spk_handle, NULL));

    i2s_std_config_t std_cfg = {
        .clk_cfg  = I2S_STD_CLK_DEFAULT_CONFIG(SPK_SAMPLE_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = SPK_BCLK_GPIO,
            .ws   = SPK_WS_GPIO,
            .dout = SPK_DOUT_GPIO,
            .din  = I2S_GPIO_UNUSED,
        },
    };

    ESP_ERROR_CHECK(i2s_channel_init_std_mode(spk_handle, &std_cfg));
    ESP_ERROR_CHECK(i2s_channel_enable(spk_handle));

    // Byte buffer: continuous sample stream, chunk boundaries don't matter
    play_rb_handle = xRingbufferCreateWithCaps(PLAY_RB_SIZE, RINGBUF_TYPE_BYTEBUF, MALLOC_CAP_SPIRAM);
    if (play_rb_handle == NULL) {
        ESP_ERROR_CHECK(ESP_ERR_NO_MEM);
    }

    ESP_LOGI(TAG, "Speaker OK: %d Hz, BCLK=%d WS=%d DOUT=%d SD=%d, buffer %d B in PSRAM",
             SPK_SAMPLE_RATE, SPK_BCLK_GPIO, SPK_WS_GPIO, SPK_DOUT_GPIO, SPK_SD_GPIO, PLAY_RB_SIZE);
}

/* =========================================================================
 *  Server
 * ========================================================================= */

void ws_init(void)
{
    const esp_websocket_client_config_t ws_cfg = {
        .uri         = WS_URI,
        .buffer_size = 4096,    // a server audio chunk (2048 B) fits in one event
    };

    ws_handle = esp_websocket_client_init(&ws_cfg);
    if (ws_handle == NULL) {
        ESP_ERROR_CHECK(ESP_ERR_NO_MEM);
    }

    ESP_ERROR_CHECK(esp_websocket_register_events(ws_handle, WEBSOCKET_EVENT_ANY, ws_event_handler, NULL));
    ESP_ERROR_CHECK(esp_websocket_client_start(ws_handle));
    ESP_LOGI(TAG, "WebSocket started: %s", WS_URI);
}