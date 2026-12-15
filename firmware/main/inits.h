#ifndef INITS_H
#define INITS_H

/* =========================================================================
 *  Peripheral and service initialisation (called once, from app_main)
 * ========================================================================= */

void nvs_init(void);    // NVS storage (required by Wi-Fi)
void led_init(void);    // LED ring
void wifi_init(void);   // Wi-Fi; blocks until an IP address is obtained
void mk_init(void);     // I2S microphones
void afe_init(void);    // AFE: AEC, separation, VAD, WakeNet
void spk_init(void);    // I2S speaker + playback buffer
void rb_init(void);     // record buffer
void ws_init(void);     // WebSocket client (connects in the background)

#endif /* INITS_H */