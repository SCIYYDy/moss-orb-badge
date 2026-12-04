#include "lvgl.h"
#include "orb_feedback.h"
#include "orb_theme.h"
#include "orb_ui.h"
#include "orb_platform_ota.h"
#include "sim_platform.h"
#include "sim_audio.h"
#include "sim_fonts.h"
#include "sim_png.h"
#include "sim_net_cli.h"
#include "sim_live_cli.h"
#include "sim_power_cli.h"

#include <SDL.h>
#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#define SIM_W ORB_SCREEN_W
#define SIM_H ORB_SCREEN_H
#define SIM_STEP_MS 16

/* Shared RGB565 backing framebuffer representing the CO5300 OLED panel */
static uint16_t s_panel_fb[SIM_W * SIM_H];
static _Alignas(64) uint16_t s_draw_buf1[SIM_W * 80];
static _Alignas(64) uint16_t s_draw_buf2[SIM_W * 80];
static uint32_t s_argb_buf[SIM_W * SIM_H];
static bool     s_fb_dirty = true;

/* Simulated touch pointer state */
static int32_t s_ptr_x = SIM_W / 2;
static int32_t s_ptr_y = SIM_H / 2;
static bool    s_ptr_pressed = false;
static bool    s_headless_realtime = false;

static void disp_flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map)
{
    const uint16_t *src = (const uint16_t *)px_map;
    int32_t w = lv_area_get_width(area);
    for (int32_t y = area->y1; y <= area->y2; y++) {
        if (y < 0 || y >= SIM_H) {
            src += w;
            continue;
        }
        int32_t x1 = area->x1 < 0 ? 0 : area->x1;
        int32_t x2 = area->x2 >= SIM_W ? (SIM_W - 1) : area->x2;
        if (x2 >= x1) {
            memcpy(&s_panel_fb[y * SIM_W + x1],
                   src + (x1 - area->x1),
                   (size_t)(x2 - x1 + 1) * sizeof(uint16_t));
        }
        src += w;
    }
    s_fb_dirty = true;
    lv_display_flush_ready(disp);
}

static void pointer_read_cb(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;
    data->point.x = s_ptr_x;
    data->point.y = s_ptr_y;
    data->state = s_ptr_pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

static void init_lvgl_common(bool live_mode, uint16_t web_port)
{
    memset(s_panel_fb, 0, sizeof(s_panel_fb));

    sim_live_lvgl_lock(UINT32_MAX);

    lv_init();
    lv_tick_set_cb(orb_platform_uptime_ms);

    lv_display_t *disp = lv_display_create(SIM_W, SIM_H);
    lv_display_set_color_format(disp, LV_COLOR_FORMAT_RGB565);
    lv_display_set_buffers(disp, s_draw_buf1, s_draw_buf2, sizeof(s_draw_buf1),
                           LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(disp, disp_flush_cb);

    lv_indev_t *indev = lv_indev_create();
    lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(indev, pointer_read_cb);

    if (!sim_fonts_init()) {
        sim_live_lvgl_unlock();
        fprintf(stderr, "orb_sim: sim_fonts_init() failed\n");
        exit(1);
    }

    orb_ota_init();

    if (!orb_ui_init()) {
        sim_live_lvgl_unlock();
        fprintf(stderr, "orb_sim: orb_ui_init() failed\n");
        exit(1);
    }

    sim_power_cli_init();
    sim_live_init(live_mode, web_port);
    sim_live_lvgl_unlock();
}

/* ---- Headless Script Runner ---- */

static void mkdir_p(const char *path)
{
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s", path);
    size_t len = strlen(tmp);
    while (len > 1 && tmp[len - 1] == '/') {
        tmp[--len] = '\0';
    }
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, 0755);
            *p = '/';
        }
    }
    mkdir(tmp, 0755);
}

static void sleep_ms_monotonic(uint32_t ms)
{
    struct timespec req = {
        .tv_sec  = (time_t)(ms / 1000U),
        .tv_nsec = (long)((ms % 1000U) * 1000000UL),
    };
    nanosleep(&req, NULL);
}

static void headless_step_ms(uint32_t total_ms)
{
    uint32_t remain = total_ms;
    if (remain == 0) {
        sim_live_lvgl_lock(UINT32_MAX);
        lv_timer_handler();
        sim_live_lvgl_unlock();
        return;
    }
    while (remain > 0) {
        uint32_t step = remain > SIM_STEP_MS ? SIM_STEP_MS : remain;
        if (s_headless_realtime) {
            sleep_ms_monotonic(step);
        }
        sim_platform_advance_ms(step);
        sim_live_lvgl_lock(UINT32_MAX);
        lv_timer_handler();
        sim_live_lvgl_unlock();
        remain -= step;
    }
}

static int run_headless_script(const char *script_path, const char *out_dir,
                               bool live_mode, uint16_t web_port)
{
    FILE *fp = fopen(script_path, "r");
    if (!fp) {
        fprintf(stderr, "orb_sim: cannot open script '%s': %s\n", script_path, strerror(errno));
        return 1;
    }

    mkdir_p(out_dir);
    s_headless_realtime = live_mode;
    sim_platform_init(true);
    init_lvgl_common(live_mode, web_port);

    /* Initial frame render */
    headless_step_ms(32);

    char line[512];
    int line_no = 0;
    int shots_saved = 0;

    while (fgets(line, sizeof(line), fp)) {
        line_no++;
        /* Trim leading whitespace */
        char *p = line;
        while (*p && isspace((unsigned char)*p)) p++;
        if (*p == '\0' || *p == '#') continue;

        char cmd[64] = {0};
        if (sscanf(p, "%63s", cmd) != 1) continue;

        if (strcmp(cmd, "wait") == 0) {
            int ms = 0;
            if (sscanf(p, "%*s %d", &ms) == 1 && ms >= 0) {
                headless_step_ms((uint32_t)ms);
            }
        } else if (strcmp(cmd, "down") == 0) {
            int x = 0, y = 0;
            if (sscanf(p, "%*s %d %d", &x, &y) == 2) {
                s_ptr_x = x;
                s_ptr_y = y;
                s_ptr_pressed = true;
                headless_step_ms(SIM_STEP_MS);
            }
        } else if (strcmp(cmd, "move") == 0) {
            int x = 0, y = 0;
            if (sscanf(p, "%*s %d %d", &x, &y) == 2) {
                s_ptr_x = x;
                s_ptr_y = y;
                headless_step_ms(SIM_STEP_MS);
            }
        } else if (strcmp(cmd, "drag_to") == 0) {
            int x2 = 0, y2 = 0, dur = 100;
            if (sscanf(p, "%*s %d %d %d", &x2, &y2, &dur) >= 2) {
                int x1 = s_ptr_x, y1 = s_ptr_y;
                int steps = dur / SIM_STEP_MS;
                if (steps < 1) steps = 1;
                for (int i = 1; i <= steps; i++) {
                    float t = (float)i / (float)steps;
                    s_ptr_x = x1 + (int32_t)lroundf((float)(x2 - x1) * t);
                    s_ptr_y = y1 + (int32_t)lroundf((float)(y2 - y1) * t);
                    headless_step_ms(SIM_STEP_MS);
                }
            }
        } else if (strcmp(cmd, "up") == 0) {
            s_ptr_pressed = false;
            headless_step_ms(SIM_STEP_MS);
        } else if (strcmp(cmd, "tap") == 0) {
            int x = SIM_W / 2, y = SIM_H / 2, hold = 64;
            if (sscanf(p, "%*s %d %d %d", &x, &y, &hold) >= 2) {
                s_ptr_x = x;
                s_ptr_y = y;
                s_ptr_pressed = true;
                headless_step_ms((uint32_t)(hold > 0 ? hold : SIM_STEP_MS));
                s_ptr_pressed = false;
                headless_step_ms(SIM_STEP_MS);
            }
        } else if (strcmp(cmd, "key") == 0) {
            char k[32] = {0};
            if (sscanf(p, "%*s %31s", k) == 1) {
                if (strcasecmp(k, "H") == 0 || strcasecmp(k, "PWR") == 0) {
                    sim_platform_push_btn(ORB_BTN_PWR, ORB_BTN_EVT_SHORT_CLICK);
                } else if (strcasecmp(k, "PWR_LONG") == 0) {
                    sim_platform_push_btn(ORB_BTN_PWR, ORB_BTN_EVT_LONG_PRESS);
                } else if (strcasecmp(k, "PWR_DOWN") == 0) {
                    sim_platform_push_btn(ORB_BTN_PWR, ORB_BTN_EVT_PRESS);
                } else if (strcasecmp(k, "PWR_UP") == 0) {
                    sim_platform_push_btn(ORB_BTN_PWR, ORB_BTN_EVT_RELEASE);
                } else if (strcasecmp(k, "B") == 0 || strcasecmp(k, "BOOT") == 0) {
                    sim_platform_push_btn(ORB_BTN_BOOT, ORB_BTN_EVT_SHORT_CLICK);
                } else if (strcasecmp(k, "SPACE") == 0 || strcasecmp(k, "SHAKE") == 0) {
                    sim_platform_trigger_shake();
                } else if (strcasecmp(k, "F") == 0 || strcasecmp(k, "FLIP") == 0) {
                    sim_platform_trigger_flip();
                } else {
                    fprintf(stderr, "orb_sim: line %d unknown key '%s'\n", line_no, k);
                }
                headless_step_ms(SIM_STEP_MS);
            }
        } else if (strcmp(cmd, "tilt") == 0) {
            float tx = 0.0f, ty = 0.0f;
            if (sscanf(p, "%*s %f %f", &tx, &ty) == 2) {
                sim_platform_set_tilt(tx, ty);
                headless_step_ms(SIM_STEP_MS);
            }
        } else if (strcmp(cmd, "shot") == 0) {
            char fname[256] = {0};
            if (sscanf(p, "%*s %255s", fname) == 1) {
                /* Ensure pending LVGL refr completes before snapshot */
                sim_live_lvgl_lock(UINT32_MAX);
                lv_refr_now(NULL);
                sim_live_lvgl_unlock();
                char full_path[768];
                snprintf(full_path, sizeof(full_path), "%s/%s", out_dir, fname);
                if (!sim_save_png_masked(full_path, s_panel_fb, SIM_W, SIM_H)) {
                    fclose(fp);
                    return 1;
                }
                shots_saved++;
                printf("[orb_sim] saved %s (t=%ums)\n", full_path, orb_platform_uptime_ms());
            }
        } else if (sim_live_cli_handle_script(cmd, p, headless_step_ms)) {
            /* handled */
        } else if (sim_power_cli_handle_script(cmd, p, headless_step_ms)) {
            /* handled */
        } else if (sim_fonts_handle_script(cmd, p)) {
            sim_live_lvgl_lock(UINT32_MAX);
            lv_timer_handler();
            sim_live_lvgl_unlock();
            headless_step_ms(SIM_STEP_MS);
        } else if (sim_net_cli_handle_script(cmd, p)) {
            sim_live_lvgl_lock(UINT32_MAX);
            lv_timer_handler();
            sim_live_lvgl_unlock();
            headless_step_ms(SIM_STEP_MS);
        } else {
            fprintf(stderr, "orb_sim: line %d unknown command '%s'\n", line_no, cmd);
        }
    }

    fclose(fp);
    printf("[orb_sim] script complete: %d screenshots written to %s\n", shots_saved, out_dir);
    return 0;
}

/* ---- Interactive SDL2 Mode ---- */

static int run_interactive_sdl(bool live_mode, uint16_t web_port)
{
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS | SDL_INIT_AUDIO) != 0) {
        fprintf(stderr, "orb_sim: SDL_Init failed: %s\n", SDL_GetError());
        return 1;
    }

    SDL_Window *win = SDL_CreateWindow(
        live_mode ? "moss-orb-badge Simulator [LIVE] (466x466)"
                  : "moss-orb-badge Simulator [FAKE] (466x466)",
        SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
        SIM_W, SIM_H,
        SDL_WINDOW_SHOWN
    );
    if (!win) {
        fprintf(stderr, "orb_sim: SDL_CreateWindow failed: %s\n", SDL_GetError());
        SDL_Quit();
        return 1;
    }

    SDL_Renderer *ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    if (!ren) {
        ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_SOFTWARE);
    }
    SDL_Texture *tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888,
                                         SDL_TEXTUREACCESS_STREAMING, SIM_W, SIM_H);

    sim_platform_init(false);
    init_lvgl_common(live_mode, web_port);

    printf("moss-orb-badge macOS simulator ready (466x466).\n"
           "Controls:\n"
           "  Mouse drag/click : Touch screen\n"
           "  WASD / Arrows    : Tilt IMU\n"
           "  Space            : Shake IMU\n"
           "  F                : Flip IMU (face-up <-> face-down)\n"
           "  H                : PWR key (Home)\n"
           "  B                : BOOT key\n"
           "  M                : Toggle feedback mute\n"
           "  T                : Toggle 10x power/idle time scale\n"
           "  L                : Cycle battery (normal / 12%% low / charging)\n"
           "  K                : Toggle SNTP night time (23:00 / 14:00)\n"
           "  U                : Simulate IMU pick-up wake\n"
           "  P                : Save screenshot to sim_shot.png\n"
           "  Esc              : Quit\n");

    bool running = true;
    uint64_t last_ms = SDL_GetTicks64();

    while (running) {
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_QUIT) {
                running = false;
            } else if (ev.type == SDL_MOUSEBUTTONDOWN && ev.button.button == SDL_BUTTON_LEFT) {
                s_ptr_x = ev.button.x;
                s_ptr_y = ev.button.y;
                s_ptr_pressed = true;
            } else if (ev.type == SDL_MOUSEBUTTONUP && ev.button.button == SDL_BUTTON_LEFT) {
                s_ptr_x = ev.button.x;
                s_ptr_y = ev.button.y;
                s_ptr_pressed = false;
            } else if (ev.type == SDL_MOUSEMOTION) {
                s_ptr_x = ev.motion.x;
                s_ptr_y = ev.motion.y;
            } else if (ev.type == SDL_KEYDOWN && !ev.key.repeat) {
                switch (ev.key.keysym.sym) {
                    case SDLK_ESCAPE:
                        running = false;
                        break;
                    case SDLK_h:
                        sim_platform_push_btn(ORB_BTN_PWR, ORB_BTN_EVT_SHORT_CLICK);
                        break;
                    case SDLK_b:
                        sim_platform_push_btn(ORB_BTN_BOOT, ORB_BTN_EVT_SHORT_CLICK);
                        break;
                    case SDLK_SPACE:
                        sim_platform_trigger_shake();
                        break;
                    case SDLK_f:
                        sim_platform_trigger_flip();
                        break;
                    case SDLK_m:
                        orb_feedback_set_muted(!orb_feedback_is_muted());
                        printf("Feedback mute: %s\n", orb_feedback_is_muted() ? "ON" : "OFF");
                        break;
                    case SDLK_p:
                        sim_save_png_masked("sim_shot.png", s_panel_fb, SIM_W, SIM_H);
                        printf("Saved sim_shot.png\n");
                        break;
                    default:
                        sim_live_lvgl_lock(UINT32_MAX);
                        if (!sim_net_cli_handle_key((int)ev.key.keysym.sym)) {
                            (void)sim_power_cli_handle_key((int)ev.key.keysym.sym);
                        }
                        sim_live_lvgl_unlock();
                        break;
                }
            }
        }

        /* Continuous keyboard tilt polling (WASD or Arrow keys) */
        const Uint8 *ks = SDL_GetKeyboardState(NULL);
        float tx = 0.0f, ty = 0.0f;
        if (ks[SDL_SCANCODE_LEFT]  || ks[SDL_SCANCODE_A]) tx -= 0.75f;
        if (ks[SDL_SCANCODE_RIGHT] || ks[SDL_SCANCODE_D]) tx += 0.75f;
        if (ks[SDL_SCANCODE_UP]    || ks[SDL_SCANCODE_W]) ty -= 0.75f;
        if (ks[SDL_SCANCODE_DOWN]  || ks[SDL_SCANCODE_S]) ty += 0.75f;
        sim_platform_set_tilt(tx, ty);

        uint64_t now = SDL_GetTicks64();
        uint32_t dt = (uint32_t)(now - last_ms);
        last_ms = now;
        sim_platform_tick(dt);

        sim_live_lvgl_lock(UINT32_MAX);
        lv_timer_handler();
        sim_live_lvgl_unlock();

        if (s_fb_dirty || sim_platform_consume_display_dirty()) {
            s_fb_dirty = false;
            sim_apply_circle_mask_argb(s_panel_fb, s_argb_buf, SIM_W, SIM_H);
            SDL_UpdateTexture(tex, NULL, s_argb_buf, SIM_W * (int)sizeof(uint32_t));
            SDL_RenderClear(ren);
            SDL_RenderCopy(ren, tex, NULL, NULL);
            SDL_RenderPresent(ren);
        }

        SDL_Delay(5);
    }

    sim_live_shutdown();
    sim_fonts_shutdown();
    sim_platform_shutdown();
    SDL_DestroyTexture(tex);
    SDL_DestroyRenderer(ren);
    SDL_DestroyWindow(win);
    SDL_Quit();
    return 0;
}

static void print_usage(const char *argv0)
{
    printf("Usage:\n"
           "  %s [--fake|--live] [--no-aec] [--web-port <port>] [--mic-file <wav>] # Interactive 466x466 SDL2 window (default: live, macOS VPIO AEC)\n"
           "  %s --script <file> --out <dir> [--fake|--live] [--no-aec] [--web-port <port>] [--mic-file <wav>]\n"
           "                                                                       # Headless capture (default: fake; --live for real cloud)\n"
           "  %s --audio-selftest [--no-aec] [--audio-out <wav>] [--mic-file <wav>] # 3s record + WAV + playback test\n",
           argv0, argv0, argv0);
}

int main(int argc, char **argv)
{
    const char *script_path = NULL;
    const char *out_dir = "out";
    const char *mic_file = NULL;
    const char *audio_out_wav = NULL;
    bool run_audio_selftest = false;
    int  mode_override = 0; /* 0=auto, 1=live, -1=fake */
    uint16_t web_port = 8787;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--script") == 0 && i + 1 < argc) {
            script_path = argv[++i];
        } else if (strcmp(argv[i], "--out") == 0 && i + 1 < argc) {
            out_dir = argv[++i];
        } else if (strcmp(argv[i], "--mic-file") == 0 && i + 1 < argc) {
            mic_file = argv[++i];
        } else if (strcmp(argv[i], "--fake") == 0) {
            mode_override = -1;
        } else if (strcmp(argv[i], "--live") == 0) {
            mode_override = 1;
        } else if (strcmp(argv[i], "--no-aec") == 0) {
            sim_audio_set_aec_enabled(false);
        } else if (strcmp(argv[i], "--web-port") == 0 && i + 1 < argc) {
            int p = atoi(argv[++i]);
            if (p >= 0 && p <= 65535) web_port = (uint16_t)p;
        } else if (strcmp(argv[i], "--audio-selftest") == 0) {
            run_audio_selftest = true;
        } else if (strcmp(argv[i], "--audio-out") == 0 && i + 1 < argc) {
            audio_out_wav = argv[++i];
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_usage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "Unknown argument: %s\n", argv[i]);
            print_usage(argv[0]);
            return 2;
        }
    }

    if (mic_file) {
        sim_audio_set_mic_file(mic_file);
        if (!sim_audio_get_mic_file()) {
            fprintf(stderr, "orb_sim: failed to load --mic-file '%s'\n", mic_file);
            return 1;
        }
    }

    if (run_audio_selftest) {
        sim_platform_init(false);
        bool ok = sim_audio_selftest_to_wav(audio_out_wav);
        sim_platform_shutdown();
        SDL_Quit();
        return ok ? 0 : 1;
    }

    if (script_path) {
        bool live_mode = (mode_override == 1);
        int rc = run_headless_script(script_path, out_dir, live_mode, web_port);
        sim_live_shutdown();
        sim_platform_shutdown();
        return rc;
    }

    bool live_mode = (mode_override != -1);
    return run_interactive_sdl(live_mode, web_port);
}
