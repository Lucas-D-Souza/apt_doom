#include "doom_bridge.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "esp_attr.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "doomtype.h"
#include "doomstat.h"
#include "doomdef.h"
#include "d_main.h"
#include "g_game.h"
#include "i_system.h"
#include "i_video.h"
#include "i_sound.h"
#include "i_main.h"
#include "m_argv.h"
#include "m_fixed.h"
#include "m_misc.h"
#include "r_draw.h"
#include "r_fps.h"
#include "s_sound.h"
#include "st_stuff.h"
#include "w_wad.h"
#include "z_zone.h"
#include "mus2mid.h"
#include "midifile.h"
#include "oplplayer.h"

#define AUDIO_BUFFER_LENGTH (DOOM_AUDIO_RATE / TICRATE + 1)
#define NUM_MIX_CHANNELS    8

static const char *TAG = "DoomPort";

// Variaveis globais esperadas pelo PrBoom
int snd_card       = 1;
int mus_card       = 1;
int snd_samplerate = DOOM_AUDIO_RATE;
int current_palette = 0;

typedef struct {
    uint16_t unused1;
    uint16_t samplerate;
    uint16_t length;
    uint16_t unused2;
    byte samples[];
} doom_sfx_t;

typedef struct {
    const doom_sfx_t *sfx;
    size_t pos;
    float factor;
    int starttic;
} channel_t;

static channel_t              s_channels[NUM_MIX_CHANNELS];
static const doom_sfx_t      *s_sfx[NUMSFX];
static EXT_RAM_BSS_ATTR int16_t s_mixbuffer[AUDIO_BUFFER_LENGTH * 2];
static const music_player_t  *s_music_player = &opl_synth_player;
static volatile bool          s_music_playing = false;

static const char            *s_doom_argv[10];
static char                   s_rom_dir[128] = "/sdcard/roms/doom";
static int64_t                s_start_us = 0;
static int64_t                s_pause_accum_us = 0;
static int                    s_applied_gamma = 0;

// Mapeamento de 12 botoes (A tambem envia Enter e B tambem envia Backspace p/ navegar menus)
static const struct { uint32_t mask; int *key; } s_keymap[] = {
    {DOOM_BTN_UP,       &key_up},
    {DOOM_BTN_DOWN,     &key_down},
    {DOOM_BTN_LEFT,     &key_left},
    {DOOM_BTN_RIGHT,    &key_right},
    {DOOM_BTN_STRAFE_L, &key_strafeleft},
    {DOOM_BTN_STRAFE_R, &key_straferight},
    {DOOM_BTN_FIRE,     &key_fire},
    {DOOM_BTN_FIRE,     &key_enter},
    {DOOM_BTN_USE,      &key_use},
    {DOOM_BTN_USE,      &key_backspace},
    {DOOM_BTN_SPEED,    &key_speed},
    {DOOM_BTN_WEAPON,   &key_weapontoggle},
    {DOOM_BTN_ESC,      &key_escape},
    {DOOM_BTN_MAP,      &key_map},
};

// ============================================================
// VIDEO E SISTEMA
// ============================================================
void I_StartFrame(void)
{
}

void I_UpdateNoBlit(void)
{
}

void I_FinishUpdate(void)
{
    doom_bridge_present_frame();
}

bool I_StartDisplay(void)
{
    return true;
}

void I_EndDisplay(void)
{
}

void I_SetPalette(int pal)
{
    uint16_t *palette = V_BuildPalette(pal, 16);
    if (!palette) return;

    uint16_t pal_be[256];
    for (int i = 0; i < 256; i++) {
        uint16_t c = palette[i];
        pal_be[i] = (uint16_t)((c << 8) | (c >> 8));
    }
    Z_Free(palette);

    current_palette = pal;
    doom_bridge_set_palette(pal_be);
}

void I_InitGraphics(void)
{
    for (int i = 0; i < 3; i++) {
        screens[i].width      = SCREENWIDTH;
        screens[i].height     = SCREENHEIGHT;
        screens[i].byte_pitch = SCREENWIDTH;
    }

    screens[0].data        = doom_bridge_get_fb();
    screens[0].not_on_heap = true;

    screens[4].width      = SCREENWIDTH;
    screens[4].height     = (ST_SCALED_HEIGHT + 1);
    screens[4].byte_pitch = SCREENWIDTH;
}

int I_GetTimeMS(void)
{
    int64_t elapsed_us = esp_timer_get_time() - s_start_us - s_pause_accum_us;
    if (elapsed_us < 0) elapsed_us = 0;
    return (int)(elapsed_us / 1000LL);
}

int I_GetTime(void)
{
    return (int)(((int64_t)I_GetTimeMS() * TICRATE * realtic_clock_rate) / 100000LL);
}

void I_uSleep(unsigned long usecs)
{
    if (usecs >= 1000) {
        vTaskDelay(pdMS_TO_TICKS(usecs / 1000));
    } else if (usecs > 0) {
        esp_rom_delay_us((uint32_t)usecs);
    }
}

void I_SafeExit(int rc)
{
    ESP_LOGI(TAG, "I_SafeExit(%d)", rc);
    doom_bridge_on_exit(rc);
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

const char *I_DoomExeDir(void)
{
    return s_rom_dir;
}

// ============================================================
// AUDIO (SFX 8 CANAIS + MUSICA OPL NO CORE 1)
// ============================================================
void I_UpdateSoundParams(int handle, int volume, int seperation, int pitch)
{
    (void)handle;
    (void)volume;
    (void)seperation;
    (void)pitch;
}

int I_StartSound(int sfxid, int channel, int vol, int sep, int pitch, int priority)
{
    (void)channel;
    (void)vol;
    (void)sep;
    (void)pitch;
    (void)priority;

    if (sfxid <= 0 || sfxid >= NUMSFX || !s_sfx[sfxid]) {
        return -1;
    }

    if (sfxid == sfx_sawup || sfxid == sfx_sawidl || sfxid == sfx_sawful ||
        sfxid == sfx_sawhit || sfxid == sfx_stnmov || sfxid == sfx_pistol) {
        for (int i = 0; i < NUM_MIX_CHANNELS; i++) {
            if (s_channels[i].sfx == s_sfx[sfxid]) {
                s_channels[i].sfx = NULL;
            }
        }
    }

    int oldest = gametic;
    int slot = 0;
    for (int i = 0; i < NUM_MIX_CHANNELS; i++) {
        if (s_channels[i].sfx == NULL) {
            slot = i;
            break;
        } else if (s_channels[i].starttic < oldest) {
            slot = i;
            oldest = s_channels[i].starttic;
        }
    }

    channel_t *chan = &s_channels[slot];
    chan->sfx      = s_sfx[sfxid];
    chan->factor   = (float)chan->sfx->samplerate / (float)snd_samplerate;
    chan->pos      = 0;
    chan->starttic = gametic;

    return slot;
}

void I_StopSound(int handle)
{
    if (handle >= 0 && handle < NUM_MIX_CHANNELS) {
        s_channels[handle].sfx = NULL;
    }
}

bool I_SoundIsPlaying(int handle)
{
    (void)handle;
    return false;
}

bool I_AnySoundStillPlaying(void)
{
    for (int i = 0; i < NUM_MIX_CHANNELS; i++) {
        if (s_channels[i].sfx) return true;
    }
    return false;
}

static void doom_sound_task(void *arg)
{
    (void)arg;
    while (doom_bridge_is_running()) {
        if (doom_bridge_is_paused()) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }

        int vol = doom_bridge_get_volume_pct();
        if (vol <= 0) {
            vTaskDelay(pdMS_TO_TICKS(25));
            continue;
        }

        bool haveMusic = doom_bridge_is_music_enabled() && (snd_MusicVolume > 0) && s_music_playing;
        bool haveSFX   = (snd_SfxVolume > 0) && I_AnySoundStillPlaying();

        if (haveMusic) {
            s_music_player->render(s_mixbuffer, AUDIO_BUFFER_LENGTH);
        }

        if (haveSFX) {
            int16_t *ptr = s_mixbuffer;
            int16_t *end = s_mixbuffer + (AUDIO_BUFFER_LENGTH * 2);
            while (ptr < end) {
                int totalSample  = 0;
                int totalSources = 0;

                for (int i = 0; i < NUM_MIX_CHANNELS; i++) {
                    channel_t *chan = &s_channels[i];
                    if (!chan->sfx) continue;

                    size_t pos = (size_t)((float)(chan->pos++) * chan->factor);
                    if (pos >= chan->sfx->length) {
                        chan->sfx = NULL;
                    } else {
                        int sample = chan->sfx->samples[pos];
                        if (sample) {
                            totalSample += sample - 127;
                            totalSources++;
                        }
                    }
                }

                totalSample <<= 7;
                int sfx_div = 16 - snd_SfxVolume;
                if (sfx_div < 1) sfx_div = 1;
                totalSample /= sfx_div;

                if (haveMusic) {
                    totalSample += *ptr;
                    if (totalSources == 0) totalSources = 1;
                }

                if (totalSources > 0) {
                    totalSample /= totalSources;
                }

                if (totalSample > 32767)       totalSample = 32767;
                else if (totalSample < -32768) totalSample = -32768;

                *ptr++ = (int16_t)totalSample;
                *ptr++ = (int16_t)totalSample;
            }
        }

        if (!haveMusic && !haveSFX) {
            memset(s_mixbuffer, 0, sizeof(s_mixbuffer));
        } else if (vol < 100) {
            const int32_t scale = (vol * 256) / 100;
            for (int i = 0; i < AUDIO_BUFFER_LENGTH * 2; i++) {
                s_mixbuffer[i] = (int16_t)(((int32_t)s_mixbuffer[i] * scale) >> 8);
            }
        }

        doom_bridge_audio_write(s_mixbuffer, sizeof(s_mixbuffer));
    }

    vTaskDelete(NULL);
}

void I_InitSound(void)
{
    for (int i = 1; i < NUMSFX; i++) {
        if (S_sfx[i].lumpnum != -1) {
            s_sfx[i] = (const doom_sfx_t *)W_CacheLumpNum(S_sfx[i].lumpnum);
        }
    }

    s_music_player->init(snd_samplerate);
    s_music_player->setvolume(snd_MusicVolume);

    xTaskCreatePinnedToCore(doom_sound_task, "doom_sound", 4096, NULL, 3, NULL, 1);
}

void I_ShutdownSound(void)
{
    s_music_playing = false;
    s_music_player->shutdown();
}

void I_PlaySong(int handle, int looping)
{
    s_music_player->play((void *)(intptr_t)handle, looping);
    s_music_playing = true;
}

void I_PauseSong(int handle)
{
    (void)handle;
    s_music_player->pause();
    s_music_playing = false;
}

void I_ResumeSong(int handle)
{
    (void)handle;
    s_music_player->resume();
    s_music_playing = true;
}

void I_StopSong(int handle)
{
    (void)handle;
    s_music_player->stop();
    s_music_playing = false;
}

void I_UnRegisterSong(int handle)
{
    s_music_player->unregistersong((void *)(intptr_t)handle);
}

int I_RegisterSong(const void *data, size_t len)
{
    uint8_t *mid = NULL;
    size_t midlen = 0;
    int handle = 0;

    if (mus2mid(data, len, &mid, &midlen, 64) == 0) {
        handle = (int)(intptr_t)s_music_player->registersong(mid, midlen);
    } else {
        handle = (int)(intptr_t)s_music_player->registersong(data, len);
    }

    free(mid);
    return handle;
}

void I_SetMusicVolume(int volume)
{
    s_music_player->setvolume(volume);
}

// ============================================================
// INPUT E LOOP DE TICS
// ============================================================
void I_StartTic(void)
{
    static uint32_t prev_btns = 0;

    if (doom_bridge_is_paused()) {
        int64_t t0 = esp_timer_get_time();
        doom_bridge_wait_if_paused();
        s_pause_accum_us += (esp_timer_get_time() - t0);
        R_InitInterpolation();
    }

    int want_gamma = doom_bridge_get_gamma();
    if (want_gamma != s_applied_gamma) {
        s_applied_gamma = want_gamma;
        usegamma = want_gamma;
        I_SetPalette(current_palette);
    }

    uint32_t btns    = doom_bridge_get_buttons();
    uint32_t changed = prev_btns ^ btns;

    if (changed) {
        event_t ev = {0};
        const size_t n = sizeof(s_keymap) / sizeof(s_keymap[0]);
        for (size_t i = 0; i < n; i++) {
            if (changed & s_keymap[i].mask) {
                ev.type  = (btns & s_keymap[i].mask) ? ev_keydown : ev_keyup;
                ev.data1 = *(s_keymap[i].key);
                D_PostEvent(&ev);
            }
        }
        prev_btns = btns;
    }
}

void I_Init(void)
{
    snd_channels    = NUM_MIX_CHANNELS;
    snd_samplerate  = DOOM_AUDIO_RATE;
    snd_MusicVolume = 12;
    snd_SfxVolume   = 15;
    s_applied_gamma = doom_bridge_get_gamma();
    usegamma        = s_applied_gamma;
}

void doom_port_run(const char *iwad_path, const char *pwad_path,
                   const char *rom_dir, const char *save_dir)
{
    snprintf(s_rom_dir, sizeof(s_rom_dir), "%s", rom_dir ? rom_dir : "/sdcard/roms/doom");

    s_start_us       = esp_timer_get_time();
    s_pause_accum_us = 0;

    SCREENWIDTH  = DOOM_FB_W;
    SCREENHEIGHT = DOOM_FB_H;

    int argc = 0;
    s_doom_argv[argc++] = "doom";
    s_doom_argv[argc++] = "-save";
    s_doom_argv[argc++] = save_dir;
    s_doom_argv[argc++] = "-iwad";
    s_doom_argv[argc++] = iwad_path;
    if (pwad_path && pwad_path[0] != '\0') {
        s_doom_argv[argc++] = "-file";
        s_doom_argv[argc++] = pwad_path;
    }
    s_doom_argv[argc] = NULL;

    myargc = argc;
    myargv = s_doom_argv;

    ESP_LOGI(TAG, "Iniciando PrBoom: IWAD='%s' PWAD='%s'",
             iwad_path, pwad_path ? pwad_path : "");

    Z_Init();
    D_DoomMain(); // Nao retorna
}
