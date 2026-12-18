#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <string>
#include <sys/stat.h>
#include <vector>

#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lvgl.h"

#include "apt_splash.hpp"
#include "doom_bridge.h"
#include "emu_hal.hpp"

namespace {

constexpr const char *kTag     = "AptDOOM";
constexpr const char *kRomDir  = "/sdcard/roms/doom";
constexpr const char *kSaveDir = "/sdcard/saves/doom";

// Geometria Retrato: 320x240 nativo 1:1 (coordenadas pares p/ CO5300)
constexpr int kDstW       = DOOM_FB_W; // 320
constexpr int kDstH       = DOOM_FB_H; // 240
constexpr int kSliceDstH  = 12;
constexpr int kSliceCount = kDstH / kSliceDstH; // 20 fatias
constexpr int kVideoX     = 44;
constexpr int kVideoY     = 58;

// Geometria Paisagem: 480x360 (1,5x exato sobre 320x240, 90° anti-horario)
// Reaproveita os mesmos buffers DMA (360 * 12 = 4320 px <= 320 * 20 = 6400 px)
constexpr int kLandW       = 480; // 320 * 3 / 2 (ao longo de py fisico)
constexpr int kLandH       = 360; // 240 * 3 / 2 (ao longo de px fisico)
constexpr int kLandPxStart = 24;  // 24..384 (par)
constexpr int kLandPyStart = 10;  // 10..490 (par)
constexpr int kLandSlicePy = 12;  // 4 grupos de 3 linhas fisicas = 8 colunas fonte
constexpr int kLandSlices  = kLandW / kLandSlicePy; // 40 fatias
constexpr int kDmaBufPixels = (kDstW * kSliceDstH > kLandH * kLandSlicePy)
                              ? (kDstW * kSliceDstH)
                              : (kLandH * kLandSlicePy); // 4320 px (8,64 KB cada)

struct WadEntry {
    std::string filename;
    std::string display_name;
    std::string full_path;
    bool        is_iwad = false;
};

// Paleta 8-bit -> RGB565 BE e buffer de transposicao paisagem em DRAM (ultra rapido)
DRAM_ATTR uint16_t s_pal_be[256]                  = {};
DRAM_ATTR uint8_t  s_land_cols[8][DOOM_FB_H]      = {};

// Framebuffer persistente do PrBoom + copia para blit assincrono no Core 1 (PSRAM)
uint8_t  *s_doom_fb    = nullptr; // 320 x 240 (PSRAM)
uint8_t  *s_blit_fb    = nullptr; // 320 x 240 (PSRAM)
uint16_t *s_dma_buf[2] = {nullptr, nullptr}; // 2 x 12,8 KB (SRAM DMA)
int       s_dma_idx    = 0;

// Estado geral
std::vector<WadEntry> s_wads;
std::string           s_active_iwad;
std::string           s_active_pwad;

std::atomic<int>      s_volume_pct{75};
std::atomic<bool>     s_music_on{true};
std::atomic<int>      s_gamma{1}; // Gamma leve (1/4) ajuda a legibilidade no AMOLED
std::atomic<bool>     s_running{false};
std::atomic<bool>     s_paused{false};
std::atomic<bool>     s_landscape{false};
std::atomic<bool>     s_emu_is_paused{false};
std::atomic<bool>     s_video_busy{false};
std::atomic<bool>     s_frame_ready{false};
std::atomic<bool>     s_clear_screen_req{false};
std::atomic<bool>     s_restart_app_req{false};
std::atomic<bool>     s_exit_factory{false};
std::atomic<bool>     s_menu_req{false};
std::atomic<bool>     s_resume_req{false};
std::atomic<int>      s_launch_idx{-1};
std::atomic<uint32_t> s_pad_state{0};

TaskHandle_t          s_emu_task   = nullptr;
TaskHandle_t          s_video_task = nullptr;
TaskHandle_t          s_input_task = nullptr;

// Estatisticas de FPS (log a cada 5 s)
int64_t               s_fps_t0     = 0;
int                   s_fps_frames = 0;

// Objetos LVGL
lv_obj_t *s_scr_menu       = nullptr;
lv_obj_t *s_scr_play       = nullptr;
lv_obj_t *s_pause_ov       = nullptr;
lv_obj_t *s_lbl_menu_sub   = nullptr;
lv_obj_t *s_lbl_menu_ctrl  = nullptr;
lv_obj_t *s_lbl_menu_pair  = nullptr;
lv_obj_t *s_lbl_vol        = nullptr;
lv_obj_t *s_lbl_mus        = nullptr;
lv_obj_t *s_lbl_gamma      = nullptr;
lv_obj_t *s_lbl_pause_ctrl = nullptr;
lv_obj_t *s_lbl_status     = nullptr;

// ============================================================
// UTILITARIOS DE ARQUIVOS WAD
// ============================================================
void ensure_dir(const char *path)
{
    struct stat st = {};
    if (stat(path, &st) != 0) mkdir(path, 0777);
}

bool has_wad_ext(const std::string &name)
{
    size_t dot = name.find_last_of('.');
    if (dot == std::string::npos) return false;
    std::string ext = name.substr(dot);
    for (char &c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return (ext == ".wad");
}

std::string strip_ext(const std::string &name)
{
    size_t pos = name.find_last_of('.');
    return (pos == std::string::npos) ? name : name.substr(0, pos);
}

bool check_is_iwad(const std::string &path)
{
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) return false;
    char hdr[4] = {};
    size_t n = fread(hdr, 1, 4, f);
    fclose(f);
    return (n == 4 && hdr[0] == 'I' && hdr[1] == 'W' && hdr[2] == 'A' && hdr[3] == 'D');
}

void scan_wads(void)
{
    s_wads.clear();
    if (!emu_hal::sd_is_mounted()) return;

    ensure_dir("/sdcard/roms");
    ensure_dir(kRomDir);
    ensure_dir("/sdcard/saves");
    ensure_dir(kSaveDir);

    DIR *dir = opendir(kRomDir);
    if (!dir) return;

    struct dirent *ent = nullptr;
    while ((ent = readdir(dir)) != nullptr) {
        if (ent->d_name[0] == '.') continue;
        std::string fname = ent->d_name;
        if (!has_wad_ext(fname)) continue;
        // Ignora eventual prboom.wad solto no SD (ja esta embutido no binario)
        std::string lower = fname;
        for (char &c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (lower == "prboom.wad") continue;

        WadEntry w;
        w.filename     = fname;
        w.full_path    = std::string(kRomDir) + "/" + fname;
        w.is_iwad      = check_is_iwad(w.full_path);
        w.display_name = (w.is_iwad ? "" : "[MOD] ") + strip_ext(fname);
        s_wads.push_back(std::move(w));
    }
    closedir(dir);

    // Lista IWADs primeiro, depois PWADs em ordem alfabetica
    std::sort(s_wads.begin(), s_wads.end(), [](const WadEntry &a, const WadEntry &b) {
        if (a.is_iwad != b.is_iwad) return a.is_iwad > b.is_iwad;
        return a.display_name < b.display_name;
    });
    ESP_LOGI(kTag, "Encontrados %u WADs em %s", (unsigned)s_wads.size(), kRomDir);
}

void restart_to_wad_menu(void)
{
    // Reinicia direto nesta particao OTA para zerar todo o estado estatico do PrBoom
    const esp_partition_t *running = esp_ota_get_running_partition();
    if (running) {
        esp_ota_set_boot_partition(running);
    }
    emu_hal::audio_stop();
    vTaskDelay(pdMS_TO_TICKS(50));
    esp_restart();
}

void update_menu_ctrl_labels(void)
{
    bool en   = emu_hal::ext_pad_is_enabled();
    bool conn = emu_hal::ext_pad_is_connected();
    bool pair = emu_hal::ext_pad_is_pairing();

    if (s_lbl_menu_sub) {
        const char *cst = pair ? "Pareando..." : (conn ? "Ctrl OK" : (en ? "Aguard. Ctrl" : "Touch"));
        lv_label_set_text_fmt(s_lbl_menu_sub, "%s  |  Bat: %u%%",
                              cst, (unsigned)emu_hal::get_battery_percent());
    }
    if (s_lbl_menu_ctrl) {
        lv_label_set_text(s_lbl_menu_ctrl, en ? "Ctrl Ext: ON" : "Ctrl Ext: OFF");
    }
    if (s_lbl_menu_pair) {
        lv_label_set_text(s_lbl_menu_pair, pair ? "Pareando..." : "Parear");
    }
}

void update_pause_ctrl_label(void)
{
    if (!s_lbl_pause_ctrl) return;
    const char *st = emu_hal::ext_pad_is_pairing() ? "Pareando..."
                   : (emu_hal::ext_pad_is_connected() ? "OK"
                   : (emu_hal::ext_pad_is_enabled() ? "ON" : "OFF"));
    lv_label_set_text_fmt(s_lbl_pause_ctrl, "Ctrl Ext: %s (Toque p/ Parear)", st);
}

// ============================================================
// PIPELINE DE VIDEO NO CORE 1: RETRATO 1:1 E PAISAGEM 1,5x
// ============================================================
void IRAM_ATTR doom_blit_portrait(const uint8_t *fb)
{
    for (int slice = 0; slice < kSliceCount; slice++) {
        uint16_t *out = s_dma_buf[s_dma_idx];
        s_dma_idx ^= 1;

        int y_base = slice * kSliceDstH;
        const uint8_t *src = fb + y_base * kDstW;
        uint16_t *dst = out;
        constexpr int kPixels = kDstW * kSliceDstH;

        for (int i = 0; i < kPixels; i += 4) {
            dst[i + 0] = s_pal_be[src[i + 0]];
            dst[i + 1] = s_pal_be[src[i + 1]];
            dst[i + 2] = s_pal_be[src[i + 2]];
            dst[i + 3] = s_pal_be[src[i + 3]];
        }

        int y0 = kVideoY + y_base;
        emu_hal::display_draw_bitmap(kVideoX, y0, kVideoX + kDstW, y0 + kSliceDstH, out);
    }
}

void IRAM_ATTR doom_blit_landscape(const uint8_t *fb)
{
    for (int slice = 0; slice < kLandSlices; slice++) {
        uint16_t *out = s_dma_buf[s_dma_idx];
        s_dma_idx ^= 1;

        int py_off  = slice * kLandSlicePy;
        int sx_base = (kLandSlices - 1 - slice) * 8;

        // Transpoe 8 colunas 8-bit da PSRAM para DRAM (1,9 KB)
        const uint8_t *row_ptr = fb + sx_base;
        for (int y = 0; y < DOOM_FB_H; y++) {
            s_land_cols[0][y] = row_ptr[0];
            s_land_cols[1][y] = row_ptr[1];
            s_land_cols[2][y] = row_ptr[2];
            s_land_cols[3][y] = row_ptr[3];
            s_land_cols[4][y] = row_ptr[4];
            s_land_cols[5][y] = row_ptr[5];
            s_land_cols[6][y] = row_ptr[6];
            s_land_cols[7][y] = row_ptr[7];
            row_ptr += DOOM_FB_W;
        }

        int prev_sx = -1;
        uint16_t *dst_row = out;

        for (int r = 0; r < kLandSlicePy; r++) {
            int lx  = (kLandW - 1) - (py_off + r);
            int rem = lx % 3;
            int sx  = (lx / 3) * 2 + (rem == 2 ? 1 : 0);

            if (sx == prev_sx && r > 0) {
                memcpy(dst_row, dst_row - kLandH, kLandH * sizeof(uint16_t));
            } else {
                const uint8_t *col = s_land_cols[sx - sx_base];
                uint16_t *d = dst_row;
                for (int i = 0; i < DOOM_FB_H; i += 2) {
                    uint16_t p0 = s_pal_be[col[i + 0]];
                    uint16_t p1 = s_pal_be[col[i + 1]];
                    d[0] = p0;
                    d[1] = p0;
                    d[2] = p1;
                    d += 3;
                }
                prev_sx = sx;
            }
            dst_row += kLandH;
        }

        int py0 = kLandPyStart + py_off;
        emu_hal::display_draw_bitmap(kLandPxStart, py0,
                                     kLandPxStart + kLandH, py0 + kLandSlicePy, out);
    }
}

void video_task_fn(void *)
{
    while (s_running.load(std::memory_order_acquire)) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(50));
        if (!s_running.load(std::memory_order_acquire)) break;

        if (s_clear_screen_req.load(std::memory_order_acquire)) {
            s_video_busy.store(true, std::memory_order_release);
            emu_hal::display_clear_black();
            s_video_busy.store(false, std::memory_order_release);
            s_clear_screen_req.store(false, std::memory_order_release);
            continue;
        }

        if (!s_frame_ready.load(std::memory_order_acquire)) continue;

        if (s_paused.load(std::memory_order_acquire)) {
            s_frame_ready.store(false, std::memory_order_release);
            continue;
        }

        s_video_busy.store(true, std::memory_order_release);
        if (s_blit_fb && s_dma_buf[0] && s_dma_buf[1]) {
            if (s_landscape.load(std::memory_order_relaxed)) {
                doom_blit_landscape(s_blit_fb);
            } else {
                doom_blit_portrait(s_blit_fb);
            }
        }
        s_video_busy.store(false, std::memory_order_release);
        s_frame_ready.store(false, std::memory_order_release);
    }

    s_clear_screen_req.store(false, std::memory_order_release);
    s_video_busy.store(false, std::memory_order_release);
    s_frame_ready.store(false, std::memory_order_release);
    emu_hal::display_wait_flush();
    s_video_task = nullptr;
    vTaskDelete(nullptr);
}

// ============================================================
// SINCRONIZACAO DE PAUSA E ORIENTACAO (CORE 0 <-> CORE 1)
// ============================================================
void pause_emu_sync(void)
{
    s_paused.store(true, std::memory_order_release);
    if (s_emu_task) {
        int waited = 0;
        while (!s_emu_is_paused.load(std::memory_order_acquire) && waited < 600) {
            vTaskDelay(pdMS_TO_TICKS(5));
            waited += 5;
        }
    }
    if (s_video_task) {
        int waited = 0;
        while ((s_video_busy.load(std::memory_order_acquire) ||
                s_frame_ready.load(std::memory_order_acquire)) && waited < 400) {
            vTaskDelay(pdMS_TO_TICKS(5));
            waited += 5;
        }
    }
    emu_hal::display_wait_flush();
}

void apply_orientation_surface(bool landscape, bool lvgl_already_paused)
{
    s_landscape.store(landscape, std::memory_order_relaxed);
    if (landscape) {
        if (!lvgl_already_paused) {
            emu_hal::display_pause_lvgl(true);
        }
        if (s_video_task) {
            s_clear_screen_req.store(true, std::memory_order_release);
            xTaskNotifyGive(s_video_task);
            int waited = 0;
            while (s_clear_screen_req.load(std::memory_order_acquire) && waited < 400) {
                vTaskDelay(pdMS_TO_TICKS(5));
                waited += 5;
            }
        }
    } else {
        if (lvgl_already_paused) {
            emu_hal::display_pause_lvgl(false);
        }
        if (emu_hal::display_lock(300)) {
            if (s_pause_ov) lv_obj_add_flag(s_pause_ov, LV_OBJ_FLAG_HIDDEN);
            if (s_scr_play) lv_obj_invalidate(s_scr_play);
            emu_hal::display_unlock();
        }
        vTaskDelay(pdMS_TO_TICKS(35));
        emu_hal::display_pause_lvgl(true);
    }
}

void set_pause_status(const char *msg)
{
    if (s_lbl_status) lv_label_set_text(s_lbl_status, msg);
}

void resume_game_from_pause(void)
{
    if (!emu_hal::display_lock(300)) return;
    if (s_pause_ov) lv_obj_add_flag(s_pause_ov, LV_OBJ_FLAG_HIDDEN);
    emu_hal::display_unlock();

    apply_orientation_surface(emu_hal::ext_pad_is_connected(), false);
    emu_hal::ext_pad_set_status("DOOM", false);
    s_paused.store(false, std::memory_order_release);
}

void open_pause_menu(void)
{
    pause_emu_sync();
    emu_hal::ext_pad_set_status("DOOM", true);

    emu_hal::display_pause_lvgl(false);
    if (emu_hal::display_lock(300)) {
        if (s_lbl_vol)   lv_label_set_text_fmt(s_lbl_vol, "Volume: %d%%", s_volume_pct.load());
        if (s_lbl_mus)   lv_label_set_text(s_lbl_mus, s_music_on.load() ? "Musica OPL: ON" : "Musica OPL: OFF");
        if (s_lbl_gamma) lv_label_set_text_fmt(s_lbl_gamma, "Brilho Gamma: %d/4", s_gamma.load());
        update_pause_ctrl_label();
        set_pause_status("Use ESC no jogo p/ Save/Load");
        if (s_pause_ov) lv_obj_remove_flag(s_pause_ov, LV_OBJ_FLAG_HIDDEN);
        if (s_scr_play) lv_obj_invalidate(s_scr_play);
        emu_hal::display_unlock();
    }
}

// ============================================================
// TASKS: INPUT (CORE 0) E PRBOOM ENGINE (CORE 0)
// ============================================================
void input_poll_task_fn(void *)
{
    EmuTouchPoint pts[5];
    bool prev_menu     = false;
    bool prev_ext_menu = false;

    while (s_running.load(std::memory_order_relaxed)) {
        if (emu_hal::poll_menu_hw_button()) {
            s_menu_req.store(true);
        }

        uint16_t ext = emu_hal::ext_pad_get_buttons();
        bool ext_menu = (ext & APT_BTN_MENU) != 0;
        if (ext_menu && !prev_ext_menu) {
            s_menu_req.store(true);
        }
        prev_ext_menu = ext_menu;

        if (s_paused.load(std::memory_order_relaxed)) {
            s_pad_state.store(0);
            prev_menu = false;
            vTaskDelay(pdMS_TO_TICKS(25));
            continue;
        }

        uint32_t mask = 0;
        if (ext & APT_BTN_UP)     mask |= DOOM_BTN_UP;
        if (ext & APT_BTN_DOWN)   mask |= DOOM_BTN_DOWN;
        if (ext & APT_BTN_LEFT)   mask |= DOOM_BTN_LEFT;
        if (ext & APT_BTN_RIGHT)  mask |= DOOM_BTN_RIGHT;
        if (ext & APT_BTN_A)      mask |= DOOM_BTN_FIRE;
        if (ext & APT_BTN_B)      mask |= DOOM_BTN_USE;
        if (ext & APT_BTN_X)      mask |= DOOM_BTN_WEAPON;
        if (ext & APT_BTN_Y)      mask |= DOOM_BTN_SPEED;
        if (ext & APT_BTN_L)      mask |= DOOM_BTN_STRAFE_L;
        if (ext & APT_BTN_R)      mask |= DOOM_BTN_STRAFE_R;
        if (ext & APT_BTN_START)  mask |= DOOM_BTN_ESC;
        if (ext & APT_BTN_SELECT) mask |= DOOM_BTN_MAP;

        bool menu_hit = false;

        if (!s_landscape.load(std::memory_order_relaxed)) {
            uint8_t n = emu_hal::touch_read_multi(pts, 5);
            for (uint8_t i = 0; i < n; i++) {
                int tx = pts[i].x;
                int ty = pts[i].y;

                // Barra superior (y < 52): L | MAP | MENU | ESC | R
                if (ty < 52) {
                    if (tx < 102)       mask |= DOOM_BTN_STRAFE_L;
                    else if (tx < 168)  mask |= DOOM_BTN_MAP;
                    else if (tx <= 242) menu_hit = true;
                    else if (tx < 308)  mask |= DOOM_BTN_ESC;
                    else                mask |= DOOM_BTN_STRAFE_R;
                    continue;
                }

                // Area inferior (y >= 304): D-Pad a esquerda, losango WPN/RUN/FIRE/USE a direita
                if (ty >= 304) {
                    if (tx < 195) {
                        int dx = tx - 98;
                        int dy = ty - 404;
                        if (dx < -18)      mask |= DOOM_BTN_LEFT;
                        else if (dx > 18)  mask |= DOOM_BTN_RIGHT;
                        if (dy < -18)      mask |= DOOM_BTN_UP;
                        else if (dy > 18)  mask |= DOOM_BTN_DOWN;
                    } else {
                        auto near = [&](int cx, int cy, int r2) {
                            int dx = tx - cx;
                            int dy = ty - cy;
                            return (dx * dx + dy * dy) <= r2;
                        };
                        constexpr int kHitR2 = 34 * 34;
                        if (near(302, 354, kHitR2)) mask |= DOOM_BTN_WEAPON;
                        if (near(254, 400, kHitR2)) mask |= DOOM_BTN_SPEED;
                        if (near(350, 400, kHitR2)) mask |= DOOM_BTN_FIRE;
                        if (near(302, 446, kHitR2)) mask |= DOOM_BTN_USE;
                    }
                }
            }
        }

        if (menu_hit && !prev_menu) {
            s_menu_req.store(true);
        }
        prev_menu = menu_hit;
        s_pad_state.store(mask, std::memory_order_relaxed);
        vTaskDelay(pdMS_TO_TICKS(s_landscape.load(std::memory_order_relaxed) ? 16 : 12));
    }

    s_pad_state.store(0);
    s_input_task = nullptr;
    vTaskDelete(nullptr);
}

void doom_emu_task_fn(void *)
{
    doom_port_run(s_active_iwad.c_str(),
                  s_active_pwad.empty() ? nullptr : s_active_pwad.c_str(),
                  kRomDir,
                  kSaveDir);
    s_emu_task = nullptr;
    vTaskDelete(nullptr);
}

// ============================================================
// UI LVGL: TELA DE WADS + TELA DE JOGO + OVERLAY DE PAUSA
// ============================================================
void make_pill_visual(lv_obj_t *parent, int x, int y, int w, int h, const char *txt, uint32_t col)
{
    lv_obj_t *box = lv_obj_create(parent);
    lv_obj_set_pos(box, x, y);
    lv_obj_set_size(box, w, h);
    lv_obj_set_style_radius(box, h / 2, 0);
    lv_obj_set_style_bg_color(box, lv_color_hex(col), 0);
    lv_obj_set_style_border_color(box, lv_color_hex(0x475569), 0);
    lv_obj_set_style_border_width(box, 1, 0);
    lv_obj_set_style_pad_all(box, 0, 0);
    lv_obj_clear_flag(box, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));

    lv_obj_t *l = lv_label_create(box);
    lv_label_set_text(l, txt);
    lv_obj_set_style_text_font(l, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(l, lv_color_white(), 0);
    lv_obj_center(l);
}

void make_round_visual(lv_obj_t *parent, int cx, int cy, int diam, const char *txt, uint32_t col, uint32_t border)
{
    lv_obj_t *btn = lv_obj_create(parent);
    lv_obj_set_pos(btn, cx - diam / 2, cy - diam / 2);
    lv_obj_set_size(btn, diam, diam);
    lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(col), 0);
    lv_obj_set_style_border_color(btn, lv_color_hex(border), 0);
    lv_obj_set_style_border_width(btn, 2, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_clear_flag(btn, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));

    lv_obj_t *l = lv_label_create(btn);
    lv_label_set_text(l, txt);
    lv_obj_set_style_text_font(l, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(l, lv_color_white(), 0);
    lv_obj_center(l);
}

void build_menu_screen(void)
{
    if (!emu_hal::display_lock(500)) return;

    lv_obj_t *old = s_scr_menu;
    s_scr_menu = lv_obj_create(nullptr);
    lv_obj_set_style_bg_color(s_scr_menu, lv_color_black(), 0);
    lv_obj_clear_flag(s_scr_menu, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *hdr = lv_label_create(s_scr_menu);
    lv_label_set_text(hdr, "DOOM (PrBoom)");
    lv_obj_set_style_text_font(hdr, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(hdr, lv_color_hex(0xEF4444), 0);
    lv_obj_align(hdr, LV_ALIGN_TOP_MID, 0, 12);

    s_lbl_menu_sub = lv_label_create(s_scr_menu);
    lv_obj_set_style_text_font(s_lbl_menu_sub, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_lbl_menu_sub, lv_color_hex(0x94A3B8), 0);
    lv_obj_align(s_lbl_menu_sub, LV_ALIGN_TOP_MID, 0, 38);

    lv_obj_t *b_ctrl = lv_button_create(s_scr_menu);
    lv_obj_set_pos(b_ctrl, 24, 62);
    lv_obj_set_size(b_ctrl, 186, 36);
    lv_obj_set_style_radius(b_ctrl, 10, 0);
    lv_obj_set_style_bg_color(b_ctrl, lv_color_hex(0x1E293B), 0);
    lv_obj_set_style_shadow_width(b_ctrl, 0, 0);
    lv_obj_add_event_cb(b_ctrl, [](lv_event_t *) {
        emu_hal::haptic_click();
        emu_hal::ext_pad_set_enabled(!emu_hal::ext_pad_is_enabled());
        update_menu_ctrl_labels();
    }, LV_EVENT_CLICKED, nullptr);
    s_lbl_menu_ctrl = lv_label_create(b_ctrl);
    lv_obj_set_style_text_font(s_lbl_menu_ctrl, &lv_font_montserrat_14, 0);
    lv_obj_center(s_lbl_menu_ctrl);

    lv_obj_t *b_pair = lv_button_create(s_scr_menu);
    lv_obj_set_pos(b_pair, 220, 62);
    lv_obj_set_size(b_pair, 166, 36);
    lv_obj_set_style_radius(b_pair, 10, 0);
    lv_obj_set_style_bg_color(b_pair, lv_color_hex(0xB91C1C), 0);
    lv_obj_set_style_shadow_width(b_pair, 0, 0);
    lv_obj_add_event_cb(b_pair, [](lv_event_t *) {
        emu_hal::haptic_click();
        emu_hal::ext_pad_start_pairing(15000);
        update_menu_ctrl_labels();
    }, LV_EVENT_CLICKED, nullptr);
    s_lbl_menu_pair = lv_label_create(b_pair);
    lv_obj_set_style_text_font(s_lbl_menu_pair, &lv_font_montserrat_14, 0);
    lv_obj_center(s_lbl_menu_pair);

    update_menu_ctrl_labels();

    lv_obj_t *list = lv_obj_create(s_scr_menu);
    lv_obj_set_size(list, 376, 326);
    lv_obj_align(list, LV_ALIGN_TOP_MID, 0, 106);
    lv_obj_set_style_bg_opa(list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(list, 0, 0);
    lv_obj_set_style_pad_all(list, 4, 0);
    lv_obj_set_style_pad_row(list, 8, 0);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);

    if (s_wads.empty()) {
        lv_obj_t *hint = lv_label_create(list);
        lv_label_set_text(hint,
            "Nenhum arquivo .wad encontrado.\n"
            "Copie doom1.wad / doom.wad / doom2.wad para /sdcard/roms/doom/.");
        lv_obj_set_style_text_font(hint, &lv_font_montserrat_16, 0);
        lv_obj_set_style_text_color(hint, lv_color_hex(0x94A3B8), 0);
        lv_label_set_long_mode(hint, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(hint, 352);
    } else {
        for (size_t i = 0; i < s_wads.size(); i++) {
            lv_obj_t *btn = lv_button_create(list);
            lv_obj_set_size(btn, lv_pct(100), 48);
            lv_obj_set_style_radius(btn, 12, 0);
            lv_obj_set_style_bg_color(btn, lv_color_hex(0x111827), 0);
            lv_obj_set_style_border_color(btn, lv_color_hex(0x3F1D1D), 0);
            lv_obj_set_style_border_width(btn, 1, 0);
            lv_obj_set_user_data(btn, reinterpret_cast<void *>(i));
            lv_obj_add_event_cb(btn, [](lv_event_t *e) {
                auto idx = reinterpret_cast<size_t>(
                    lv_obj_get_user_data(static_cast<lv_obj_t *>(lv_event_get_target(e))));
                emu_hal::haptic_click();
                s_launch_idx.store(static_cast<int>(idx));
            }, LV_EVENT_CLICKED, nullptr);

            lv_obj_t *l = lv_label_create(btn);
            lv_label_set_text(l, s_wads[i].display_name.c_str());
            lv_obj_set_style_text_font(l, &lv_font_montserrat_16, 0);
            lv_obj_set_style_text_color(l, lv_color_white(), 0);
            lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
            lv_obj_set_width(l, 336);
            lv_obj_align(l, LV_ALIGN_LEFT_MID, 6, 0);
        }
    }

    lv_obj_t *btn_exit = lv_button_create(s_scr_menu);
    lv_obj_set_size(btn_exit, 316, 44);
    lv_obj_align(btn_exit, LV_ALIGN_BOTTOM_MID, 0, -24);
    lv_obj_set_style_radius(btn_exit, 12, 0);
    lv_obj_set_style_bg_color(btn_exit, lv_color_hex(0x334155), 0);
    lv_obj_add_event_cb(btn_exit, [](lv_event_t *) {
        s_exit_factory.store(true);
    }, LV_EVENT_CLICKED, nullptr);
    lv_obj_t *el = lv_label_create(btn_exit);
    lv_label_set_text(el, LV_SYMBOL_LEFT " Voltar ao Factory OS");
    lv_obj_set_style_text_font(el, &lv_font_montserrat_16, 0);
    lv_obj_center(el);

    lv_screen_load(s_scr_menu);
    if (old) lv_obj_delete(old);
    emu_hal::display_unlock();
}

void build_play_screen(void)
{
    if (!emu_hal::display_lock(500)) return;

    lv_obj_t *old = s_scr_play;
    s_scr_play = lv_obj_create(nullptr);
    lv_obj_set_style_bg_color(s_scr_play, lv_color_black(), 0);
    lv_obj_clear_flag(s_scr_play, LV_OBJ_FLAG_SCROLLABLE);

    // Moldura fina ao redor da janela 320x240
    lv_obj_t *frame = lv_obj_create(s_scr_play);
    lv_obj_set_pos(frame, kVideoX - 2, kVideoY - 2);
    lv_obj_set_size(frame, kDstW + 4, kDstH + 4);
    lv_obj_set_style_bg_color(frame, lv_color_black(), 0);
    lv_obj_set_style_border_color(frame, lv_color_hex(0x475569), 0);
    lv_obj_set_style_border_width(frame, 1, 0);
    lv_obj_set_style_radius(frame, 0, 0);
    lv_obj_clear_flag(frame, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));

    // Barra superior: L | MAP | MENU | ESC | R
    make_pill_visual(s_scr_play,  48, 14, 52, 30, "L",    0x334155);
    make_pill_visual(s_scr_play, 105, 14, 60, 30, "MAP",  0x1E293B);
    make_pill_visual(s_scr_play, 170, 14, 70, 30, "MENU", 0xB91C1C);
    make_pill_visual(s_scr_play, 245, 14, 60, 30, "ESC",  0x1E293B);
    make_pill_visual(s_scr_play, 310, 14, 52, 30, "R",    0x334155);

    // D-Pad visual (centro 98, 404)
    lv_obj_t *dp_h = lv_obj_create(s_scr_play);
    lv_obj_set_pos(dp_h, 98 - 64, 404 - 22);
    lv_obj_set_size(dp_h, 128, 44);
    lv_obj_set_style_radius(dp_h, 8, 0);
    lv_obj_set_style_bg_color(dp_h, lv_color_hex(0x1E293B), 0);
    lv_obj_set_style_border_color(dp_h, lv_color_hex(0x475569), 0);
    lv_obj_set_style_border_width(dp_h, 2, 0);
    lv_obj_clear_flag(dp_h, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));

    lv_obj_t *dp_v = lv_obj_create(s_scr_play);
    lv_obj_set_pos(dp_v, 98 - 22, 404 - 64);
    lv_obj_set_size(dp_v, 44, 128);
    lv_obj_set_style_radius(dp_v, 8, 0);
    lv_obj_set_style_bg_color(dp_v, lv_color_hex(0x1E293B), 0);
    lv_obj_set_style_border_color(dp_v, lv_color_hex(0x475569), 0);
    lv_obj_set_style_border_width(dp_v, 2, 0);
    lv_obj_clear_flag(dp_v, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));

    // Losango de acoes: WPN (cima), RUN (esq), FIRE (dir), USE (baixo)
    make_round_visual(s_scr_play, 302, 354, 52, "WPN",  0x2563EB, 0x93C5FD);
    make_round_visual(s_scr_play, 254, 400, 52, "RUN",  0x16A34A, 0x86EFAC);
    make_round_visual(s_scr_play, 350, 400, 52, "FIRE", 0xDC2626, 0xFCA5A5);
    make_round_visual(s_scr_play, 302, 446, 52, "USE",  0xD97706, 0xFDE68A);

    // Overlay de Pausa
    s_pause_ov = lv_obj_create(s_scr_play);
    lv_obj_set_size(s_pause_ov, 350, 388);
    lv_obj_center(s_pause_ov);
    lv_obj_set_style_bg_color(s_pause_ov, lv_color_hex(0x0F172A), 0);
    lv_obj_set_style_border_color(s_pause_ov, lv_color_hex(0xEF4444), 0);
    lv_obj_set_style_border_width(s_pause_ov, 2, 0);
    lv_obj_set_style_radius(s_pause_ov, 18, 0);
    lv_obj_set_style_pad_all(s_pause_ov, 10, 0);
    lv_obj_set_style_pad_row(s_pause_ov, 6, 0);
    lv_obj_set_flex_flow(s_pause_ov, LV_FLEX_FLOW_COLUMN);
    lv_obj_add_flag(s_pause_ov, LV_OBJ_FLAG_HIDDEN);

    s_lbl_status = lv_label_create(s_pause_ov);
    lv_label_set_text(s_lbl_status, "Use ESC no jogo p/ Save/Load");
    lv_obj_set_style_text_font(s_lbl_status, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_lbl_status, lv_color_hex(0xFCA5A5), 0);

    auto add_pbtn = [&](const char *txt, uint32_t col, lv_event_cb_t cb) -> lv_obj_t * {
        lv_obj_t *b = lv_button_create(s_pause_ov);
        lv_obj_set_size(b, lv_pct(100), 38);
        lv_obj_set_style_radius(b, 10, 0);
        lv_obj_set_style_bg_color(b, lv_color_hex(col), 0);
        lv_obj_set_style_shadow_width(b, 0, 0);
        lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, nullptr);
        lv_obj_t *l = lv_label_create(b);
        lv_label_set_text(l, txt);
        lv_obj_set_style_text_font(l, &lv_font_montserrat_14, 0);
        lv_obj_center(l);
        return l;
    };

    add_pbtn("Continuar", 0x059669, [](lv_event_t *) {
        s_resume_req.store(true);
    });

    s_lbl_vol = add_pbtn("Volume: 75%", 0x1E293B, [](lv_event_t *) {
        int v = (s_volume_pct.load() + 25) % 125;
        s_volume_pct.store(v);
        if (s_lbl_vol) lv_label_set_text_fmt(s_lbl_vol, "Volume: %d%%", v);
    });

    s_lbl_mus = add_pbtn("Musica OPL: ON", 0x1E293B, [](lv_event_t *) {
        bool m = !s_music_on.load();
        s_music_on.store(m);
        if (s_lbl_mus) lv_label_set_text(s_lbl_mus, m ? "Musica OPL: ON" : "Musica OPL: OFF");
    });

    s_lbl_gamma = add_pbtn("Brilho Gamma: 1/4", 0x1E293B, [](lv_event_t *) {
        int g = (s_gamma.load() + 1) % 5;
        s_gamma.store(g);
        if (s_lbl_gamma) lv_label_set_text_fmt(s_lbl_gamma, "Brilho Gamma: %d/4", g);
    });

    s_lbl_pause_ctrl = add_pbtn("Ctrl Ext: Parear", 0xB91C1C, [](lv_event_t *) {
        emu_hal::ext_pad_start_pairing(15000);
        update_pause_ctrl_label();
        set_pause_status("Aguardando controle (15s)...");
    });

    add_pbtn("Trocar WAD", 0x92400E, [](lv_event_t *) {
        s_restart_app_req.store(true);
    });

    add_pbtn("Voltar ao Factory OS", 0x7F1D1D, [](lv_event_t *) {
        s_exit_factory.store(true);
    });

    lv_screen_load(s_scr_play);
    if (old) lv_obj_delete(old);
    emu_hal::display_unlock();
}

// ============================================================
// INICIALIZACAO DA SESSAO DOOM
// ============================================================
bool start_doom_session(const WadEntry &selected)
{
    s_active_iwad.clear();
    s_active_pwad.clear();

    if (selected.is_iwad) {
        s_active_iwad = selected.full_path;
    } else {
        // Procura automaticamente o primeiro IWAD disponivel para parear com o PWAD
        for (const auto &w : s_wads) {
            if (w.is_iwad) {
                s_active_iwad = w.full_path;
                break;
            }
        }
        if (s_active_iwad.empty()) {
            ESP_LOGE(kTag, "PWAD '%s' selecionado sem nenhum IWAD em %s", selected.filename.c_str(), kRomDir);
            return false;
        }
        s_active_pwad = selected.full_path;
    }

    s_doom_fb = static_cast<uint8_t *>(
        heap_caps_calloc(DOOM_FB_W * DOOM_FB_H, 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    s_blit_fb = static_cast<uint8_t *>(
        heap_caps_calloc(DOOM_FB_W * DOOM_FB_H, 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    for (int i = 0; i < 2; i++) {
        s_dma_buf[i] = static_cast<uint16_t *>(
            heap_caps_calloc(kDmaBufPixels, sizeof(uint16_t),
                            MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    }
    if (!s_doom_fb || !s_blit_fb || !s_dma_buf[0] || !s_dma_buf[1]) {
        ESP_LOGE(kTag, "Memoria insuficiente (DMA livre=%u B, interno=%u B)",
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA),
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
        return false;
    }

    emu_hal::audio_start(DOOM_AUDIO_RATE);
    emu_hal::audio_set_boost(400); // 4.0x c/ soft-clipper

    build_play_screen();
    emu_hal::ext_pad_set_status("DOOM", false);

    s_menu_req.store(false);
    s_resume_req.store(false);
    s_clear_screen_req.store(false);
    s_frame_ready.store(false);
    s_video_busy.store(false);
    s_emu_is_paused.store(false);
    s_pad_state.store(0);
    s_fps_t0     = esp_timer_get_time();
    s_fps_frames = 0;

    s_paused.store(true, std::memory_order_release);
    s_running.store(true, std::memory_order_release);

    // Core 1 exclusivo p/ display/QSPI (mesmo core da ISR SPI2 e LVGL); Core 0 p/ PrBoom e input
    BaseType_t ok_inp = xTaskCreatePinnedToCore(input_poll_task_fn, "doom_input", 3072,  nullptr, 6, &s_input_task, 0);
    BaseType_t ok_vid = xTaskCreatePinnedToCore(video_task_fn,      "doom_video", 4096,  nullptr, 5, &s_video_task, 1);
    BaseType_t ok_emu = xTaskCreatePinnedToCore(doom_emu_task_fn,   "doom_emu",   16384, nullptr, 1, &s_emu_task,   0);

    if (ok_inp != pdPASS || ok_vid != pdPASS || ok_emu != pdPASS) {
        ESP_LOGE(kTag, "Falha ao criar tasks (inp=%d vid=%d emu=%d, livre=%u B)",
                 (int)ok_inp, (int)ok_vid, (int)ok_emu,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
        s_running.store(false);
        return false;
    }

    apply_orientation_surface(emu_hal::ext_pad_is_connected(), false);
    s_paused.store(false, std::memory_order_release);

    ESP_LOGI(kTag, "DOOM iniciado (land=%d, interno_livre=%u B)",
             s_landscape.load() ? 1 : 0,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    return true;
}

} // namespace

// ============================================================
// IMPLEMENTACAO DA PONTE C (doom_bridge.h)
// ============================================================
extern "C" uint8_t *doom_bridge_get_fb(void)
{
    return s_doom_fb;
}

extern "C" void doom_bridge_set_palette(const uint16_t *pal_be_256)
{
    if (pal_be_256) {
        memcpy(s_pal_be, pal_be_256, sizeof(s_pal_be));
    }
}

extern "C" void doom_bridge_present_frame(void)
{
    if (!s_running.load(std::memory_order_acquire) ||
        s_paused.load(std::memory_order_acquire) ||
        !s_doom_fb || !s_blit_fb || !s_video_task) {
        return;
    }

    // Se o Core 1 ainda estiver terminando o blit anterior, aguarda brevemente
    int wait_ms = 0;
    while (s_frame_ready.load(std::memory_order_acquire) && wait_ms < 25) {
        vTaskDelay(1);
        wait_ms++;
    }
    if (s_frame_ready.load(std::memory_order_acquire)) {
        return; // Mantem o loop do Doom fluido se display estiver ocupado
    }

    memcpy(s_blit_fb, s_doom_fb, DOOM_FB_W * DOOM_FB_H);
    s_frame_ready.store(true, std::memory_order_release);
    xTaskNotifyGive(s_video_task);

    if (wait_ms == 0) {
        vTaskDelay(1);
    }

    s_fps_frames++;
    int64_t now = esp_timer_get_time();
    if (now - s_fps_t0 >= 5000000LL) {
        int64_t ms = (now - s_fps_t0) / 1000;
        if (ms > 0) {
            ESP_LOGI(kTag, "Perf: draw=%d fps (land=%d, psram_livre=%u KB)",
                     static_cast<int>((s_fps_frames * 1000LL) / ms),
                     s_landscape.load() ? 1 : 0,
                     (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
        }
        s_fps_t0     = now;
        s_fps_frames = 0;
    }
}

extern "C" uint32_t doom_bridge_get_buttons(void)
{
    return s_pad_state.load(std::memory_order_relaxed);
}

extern "C" void doom_bridge_wait_if_paused(void)
{
    while (s_paused.load(std::memory_order_acquire) &&
           s_running.load(std::memory_order_acquire)) {
        s_emu_is_paused.store(true, std::memory_order_release);
        vTaskDelay(pdMS_TO_TICKS(15));
    }
    s_emu_is_paused.store(false, std::memory_order_release);
}

extern "C" bool doom_bridge_is_paused(void)
{
    return s_paused.load(std::memory_order_acquire);
}

extern "C" bool doom_bridge_is_running(void)
{
    return s_running.load(std::memory_order_acquire);
}

extern "C" int doom_bridge_get_volume_pct(void)
{
    return s_volume_pct.load(std::memory_order_relaxed);
}

extern "C" bool doom_bridge_is_music_enabled(void)
{
    return s_music_on.load(std::memory_order_relaxed);
}

extern "C" int doom_bridge_get_gamma(void)
{
    return s_gamma.load(std::memory_order_relaxed);
}

extern "C" void doom_bridge_audio_write(const int16_t *samples, size_t bytes)
{
    emu_hal::audio_write(samples, bytes, 45);
}

extern "C" void doom_bridge_on_exit(int)
{
    s_restart_app_req.store(true, std::memory_order_release);
}

// ============================================================
// ENTRY POINT
// ============================================================
extern "C" void app_main(void)
{
    emu_hal::arm_factory_fallback_boot();

    ESP_LOGI(kTag, "Iniciando apt_doom...");
    if (!emu_hal::init()) {
        emu_hal::reboot_to_factory();
    }
    emu_hal::ext_pad_set_status("DOOM", true);

    apt_splash::SplashScreen splash;
    if (emu_hal::display_lock(500)) {
        splash.show({
            .app_id          = "doom",
            .title           = "DOOM",
            .subtitle        = "PrBoom Engine",
            .fallback_symbol = LV_SYMBOL_PLAY,
            .accent_hex      = 0xEF4444,
            .min_duration_ms = 1300,
        });
        emu_hal::display_unlock();
    }

    scan_wads();
    splash.waitRemaining();
    build_menu_screen();
    if (emu_hal::display_lock(300)) {
        splash.cleanup();
        emu_hal::display_unlock();
    }

    int ui_ticks = 0;

    while (true) {
        if (s_exit_factory.load()) {
            s_running.store(false);
            emu_hal::audio_stop();
            emu_hal::reboot_to_factory();
        }

        if (s_restart_app_req.load()) {
            s_running.store(false);
            restart_to_wad_menu();
        }

        int launch = s_launch_idx.exchange(-1);
        if (launch >= 0 && launch < static_cast<int>(s_wads.size()) && !s_running.load()) {
            if (!start_doom_session(s_wads[launch])) {
                emu_hal::display_pause_lvgl(false);
                build_menu_screen();
            }
        }

        if (s_running.load()) {
            if (s_menu_req.exchange(false)) {
                if (s_paused.load()) resume_game_from_pause();
                else                 open_pause_menu();
            }

            if (s_resume_req.exchange(false)) {
                if (s_paused.load()) resume_game_from_pause();
            }

            if (!s_paused.load()) {
                bool want_land = emu_hal::ext_pad_is_connected();
                if (want_land != s_landscape.load(std::memory_order_relaxed)) {
                    ESP_LOGI(kTag, "Alternando orientacao -> land=%d", want_land ? 1 : 0);
                    pause_emu_sync();
                    apply_orientation_surface(want_land, true);
                    s_paused.store(false, std::memory_order_release);
                }
            }
        } else if ((++ui_ticks % 16) == 0) {
            if (emu_hal::display_lock(50)) {
                update_menu_ctrl_labels();
                emu_hal::display_unlock();
            }
            emu_hal::ext_pad_set_status("DOOM", true);
        }

        vTaskDelay(pdMS_TO_TICKS(30));
    }
}
