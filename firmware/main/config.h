#pragma once

#define RESET_BUTTON_GPIO       GPIO_NUM_0

#define RING_LED_GPIO           GPIO_NUM_4
#define LED_COUNT               8

#define I2S_BCLK_GPIO           GPIO_NUM_3
#define I2S_WS_GPIO             GPIO_NUM_1
#define I2S_DIN_GPIO            GPIO_NUM_2
#define SAMPLE_RATE             16000
#define AUDIO_SHIFT             13

#define SPK_BCLK_GPIO           GPIO_NUM_9
#define SPK_DOUT_GPIO           GPIO_NUM_8
#define SPK_WS_GPIO             GPIO_NUM_7
#define SPK_SD_GPIO             GPIO_NUM_44
#define SPK_SAMPLE_RATE         22050
#define SPK_VOLUME              60
#define PLAY_RB_SIZE            65536
#define WAKE_SOUND              1

#define WIFI_AP_SSID            "Hestia-Setup"
#define SERVER_NAME             "hestia"
#define SERVER_PORT             8765

#define WS_TIMEOUT              pdMS_TO_TICKS(500)

#define RB_BUFFER_SIZE          65536
#define MAX_SILENCE_FRAMES      20