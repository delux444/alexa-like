#ifndef CONFIG_H
#define CONFIG_H

/* =========================================================================
 *  Hestia satellite configuration
 * ========================================================================= */

/* ---- LED ring (WS2812) ---- */
#define RING_LED_GPIO           GPIO_NUM_4
#define LEDS_ON_RING_COUNT      8

/* ---- I2S microphones (2x ICS-43434) ---- */
#define I2S_BCLK_GPIO           GPIO_NUM_3
#define I2S_WS_GPIO             GPIO_NUM_1
#define I2S_DIN_GPIO            GPIO_NUM_2
#define SAMPLE_RATE             16000           // Hz
#define AUDIO_SHIFT             13              // 32 -> 16 bit; lower = louder (risk of clipping)

/* ---- I2S speaker (MAX98357A) ---- */
#define SPK_BCLK_GPIO           GPIO_NUM_9
#define SPK_DOUT_GPIO           GPIO_NUM_8      // amplifier DIN = ESP data output
#define SPK_WS_GPIO             GPIO_NUM_7      // LRCLK
#define SPK_SD_GPIO             GPIO_NUM_44     // ~SD_MODE: 0 = off, 1 = on
#define SPK_SAMPLE_RATE         22050           // Hz, same as the Piper voice (medium/high)
#define SPK_VOLUME              60              // 0-100; small speakers clip easily
#define SPK_HIGHPASS_HZ         350             // high-pass cut-off for speech (0 = off); removes bass a small speaker can't play
#define PLAY_RB_SIZE            65536           // playback buffer (~1.5 s), in PSRAM
#define WAKE_SOUND              1               // 1 = short sound after the wake word

/* ---- Wi-Fi ---- */
#define WIFI_SSID               "archbtw"
#define WIFI_PASS               "OleksyK73.10/"
#define WIFI_CONNECTED_BIT      BIT0

/* ---- Server ---- */
#define WS_URI                  "ws://192.168.0.200:8765"
#define WS_TIMEOUT              pdMS_TO_TICKS(500)

/* ---- Command recording ---- */
#define RB_BUFFER_SIZE          65536           // record buffer (~2 s), in PSRAM
#define MAX_SILENCE_FRAMES      20              // ~0.6 s of silence after speech = end of command

/* ---- Diagnostics ---- */
#define STATS_INTERVAL_MS       10000           // how often to log RAM / buffers / stacks (0 = off)

#endif /* CONFIG_H */