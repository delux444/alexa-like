#include "inits.h"
#include "handlers.h"
#include "config.h"
#include "esp_system.h"
#include "wifi_provisioner.h"
#include <stdio.h>
#include "leds.h"
#include "mdns.h"
#include "esp_timer.h"

void led_init(void)
{
    led_strip_config_t strip_config = {
        .strip_gpio_num         = RING_LED_GPIO,
        .max_leds               = LED_COUNT,
        .led_model              = LED_MODEL_WS2812,
        .color_component_format = LED_STRIP_COLOR_COMPONENT_FMT_GRB,
    };
    led_strip_rmt_config_t rmt_config = {
        .clk_src           = RMT_CLK_SRC_DEFAULT,
        .resolution_hz     = 10 * 1000 * 1000,
        .mem_block_symbols = 64,
        .flags.with_dma    = true,
    };
    ESP_ERROR_CHECK(led_strip_new_rmt_device(&strip_config, &rmt_config, &led_strip));
}

void wifi_init(void)
{
    wifi_prov_config_t config = WIFI_PROV_DEFAULT_CONFIG();
    config.ap_ssid = WIFI_AP_SSID;
    ESP_ERROR_CHECK(wifi_prov_start(&config));

    if (wifi_prov_wait_for_connection(pdMS_TO_TICKS(5 * 60 * 1000)) != ESP_OK) {
        esp_restart();
    }

    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
}

void mk_init(void)
{
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_AUTO, I2S_ROLE_MASTER);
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
    ESP_ERROR_CHECK(i2s_new_channel(&chan_cfg, NULL, &mk_handle));
    ESP_ERROR_CHECK(i2s_channel_init_std_mode(mk_handle, &std_cfg));
    ESP_ERROR_CHECK(i2s_channel_enable(mk_handle));
}

void afe_init(void)
{
    srmodel_list_t *models = esp_srmodel_init("model");
    ESP_ERROR_CHECK(models ? ESP_OK : ESP_ERR_NOT_FOUND);

    afe_config_t *config = afe_config_init("MMR", models, AFE_TYPE_SR, AFE_MODE_HIGH_PERF);
    CHECK_MEM(config);
    afe_handle = esp_afe_handle_from_config(config);
    afe_data = afe_handle->create_from_config(config);
    afe_config_free(config);
    CHECK_MEM(afe_data);
}

void rb_init(void)
{
    CHECK_MEM(rb_handle = xRingbufferCreateWithCaps(RB_BUFFER_SIZE, RINGBUF_TYPE_NOSPLIT, MALLOC_CAP_SPIRAM));
}

void spk_init(void)
{
    gpio_config_t sd_cfg = { .pin_bit_mask = 1ULL << SPK_SD_GPIO, .mode = GPIO_MODE_OUTPUT };
    ESP_ERROR_CHECK(gpio_config(&sd_cfg));
    gpio_set_level(SPK_SD_GPIO, 0);

    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_AUTO, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true;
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
    ESP_ERROR_CHECK(i2s_new_channel(&chan_cfg, &spk_handle, NULL));
    ESP_ERROR_CHECK(i2s_channel_init_std_mode(spk_handle, &std_cfg));
    ESP_ERROR_CHECK(i2s_channel_enable(spk_handle));

    CHECK_MEM(play_rb_handle = xRingbufferCreateWithCaps(PLAY_RB_SIZE, RINGBUF_TYPE_BYTEBUF, MALLOC_CAP_SPIRAM));
}

static void find_server(char *uri, size_t size)
{
    esp_ip4_addr_t ip;
    ESP_ERROR_CHECK(mdns_init());
    led_set_state(LED_NO_SERVER);

    while (mdns_query_a(SERVER_NAME, 3000, &ip) != ESP_OK) {
        vTaskDelay(pdMS_TO_TICKS(500));
    }

    snprintf(uri, size, "ws://" IPSTR ":%d", IP2STR(&ip), SERVER_PORT);
    mdns_free();
}

void ws_init(void)
{
    char uri[40];
    find_server(uri, sizeof(uri));

    const esp_websocket_client_config_t ws_cfg = { .uri = uri, .buffer_size = 4096, .enable_close_reconnect = true };
    CHECK_MEM(ws_handle = esp_websocket_client_init(&ws_cfg));
    ESP_ERROR_CHECK(esp_websocket_register_events(ws_handle, WEBSOCKET_EVENT_ANY, ws_event_handler, NULL));
    ESP_ERROR_CHECK(esp_websocket_client_start(ws_handle));
}

static void reset_button_check(void *arg)
{
    static int held = 0;
    held = gpio_get_level(RESET_BUTTON_GPIO) == 0 ? held + 1 : 0;
    if (held == 50) {
        led_set_state(LED_ERROR);
        wifi_prov_erase_credentials();
        vTaskDelay(pdMS_TO_TICKS(1000));
        esp_restart();
    }
}

void reset_button_init(void)
{
    gpio_config_t cfg = { .pin_bit_mask = 1ULL << RESET_BUTTON_GPIO, .mode = GPIO_MODE_INPUT, .pull_up_en = GPIO_PULLUP_ENABLE };
    ESP_ERROR_CHECK(gpio_config(&cfg));

    const esp_timer_create_args_t args = { .callback = reset_button_check, .name = "reset_button" };
    esp_timer_handle_t timer;
    ESP_ERROR_CHECK(esp_timer_create(&args, &timer));
    ESP_ERROR_CHECK(esp_timer_start_periodic(timer, 100 * 1000));
}