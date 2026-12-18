#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DOOM_FB_W          320
#define DOOM_FB_H          240
#define DOOM_AUDIO_RATE    22050

// Bitmask interno de botoes entre main.cpp e doom_port.c
#define DOOM_BTN_UP        (1u << 0)
#define DOOM_BTN_DOWN      (1u << 1)
#define DOOM_BTN_LEFT      (1u << 2)
#define DOOM_BTN_RIGHT     (1u << 3)
#define DOOM_BTN_FIRE      (1u << 4)
#define DOOM_BTN_USE       (1u << 5)
#define DOOM_BTN_SPEED     (1u << 6)
#define DOOM_BTN_WEAPON    (1u << 7)
#define DOOM_BTN_STRAFE_L  (1u << 8)
#define DOOM_BTN_STRAFE_R  (1u << 9)
#define DOOM_BTN_ESC       (1u << 10)
#define DOOM_BTN_MAP       (1u << 11)

// Funcoes implementadas em main.cpp e chamadas pelo doom_port.c
uint8_t *doom_bridge_get_fb(void);
void     doom_bridge_set_palette(const uint16_t *pal_be_256);
void     doom_bridge_present_frame(void);
uint32_t doom_bridge_get_buttons(void);
void     doom_bridge_wait_if_paused(void);
bool     doom_bridge_is_paused(void);
bool     doom_bridge_is_running(void);
int      doom_bridge_get_volume_pct(void);
bool     doom_bridge_is_music_enabled(void);
int      doom_bridge_get_gamma(void);
void     doom_bridge_audio_write(const int16_t *samples, size_t bytes);
void     doom_bridge_on_exit(int rc);

// Ponto de entrada do PrBoom implementado em doom_port.c
void doom_port_run(const char *iwad_path, const char *pwad_path,
                   const char *rom_dir, const char *save_dir);

#ifdef __cplusplus
}
#endif
