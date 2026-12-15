idf_component_register(SRCS "leds.c" "handlers.c" "inits.c" "main.c"
                    INCLUDE_DIRS "."
                    REQUIRES led_strip esp_driver_gpio esp-sr esp_driver_i2s esp_wifi nvs_flash esp_ringbuf)
