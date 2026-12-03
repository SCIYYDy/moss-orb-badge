#include "sim_fonts.h"
#include "apps/meeting/orb_meeting.h"
#include "apps/moss/orb_moss.h"
#include "fonts/orb_fonts.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static uint8_t *s_font_bufs[ORB_FONT_ID_COUNT];
static size_t   s_font_sizes[ORB_FONT_ID_COUNT];

static bool file_exists(const char *path)
{
    struct stat st;
    return (path && stat(path, &st) == 0 && S_ISREG(st.st_mode));
}

static bool resolve_fonts_dir(char *out_dir, size_t out_sz)
{
    const char *env_dir = getenv("ORB_ASSETS_DIR");
    if (env_dir && env_dir[0]) {
        snprintf(out_dir, out_sz, "%s/fonts", env_dir);
        char probe[600];
        snprintf(probe, sizeof(probe), "%s/%s", out_dir, orb_fonts_filename(ORB_FONT_ID_UI_20));
        if (file_exists(probe)) return true;
    }

    static const char *const candidates[] = {
        "assets/fonts",
        "../assets/fonts",
        "../../assets/fonts",
        "../../../assets/fonts",
    };
    for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
        char probe[600];
        snprintf(probe, sizeof(probe), "%s/%s", candidates[i], orb_fonts_filename(ORB_FONT_ID_UI_20));
        if (file_exists(probe)) {
            snprintf(out_dir, out_sz, "%s", candidates[i]);
            return true;
        }
    }
    return false;
}

bool sim_fonts_init(void)
{
    char dir[512];
    if (!resolve_fonts_dir(dir, sizeof(dir))) {
        fprintf(stderr, "sim_fonts: cannot locate assets/fonts/%s (run from repo root or set ORB_ASSETS_DIR)\n",
                orb_fonts_filename(ORB_FONT_ID_UI_20));
        return false;
    }

    bool all_ok = true;
    for (int i = 0; i < ORB_FONT_ID_COUNT; i++) {
        const char *fname = orb_fonts_filename((orb_font_id_t)i);
        char path[600];
        snprintf(path, sizeof(path), "%s/%s", dir, fname);

        FILE *fp = fopen(path, "rb");
        if (!fp) {
            fprintf(stderr, "sim_fonts: failed to open '%s': %s\n", path, strerror(errno));
            all_ok = false;
            continue;
        }
        if (fseek(fp, 0, SEEK_END) != 0) {
            fclose(fp);
            all_ok = false;
            continue;
        }
        long fsz = ftell(fp);
        if (fsz <= 0 || fseek(fp, 0, SEEK_SET) != 0) {
            fclose(fp);
            all_ok = false;
            continue;
        }

        uint8_t *buf = (uint8_t *)malloc((size_t)fsz);
        if (!buf) {
            fclose(fp);
            all_ok = false;
            continue;
        }
        size_t nread = fread(buf, 1, (size_t)fsz, fp);
        fclose(fp);

        if (nread != (size_t)fsz) {
            free(buf);
            fprintf(stderr, "sim_fonts: short read on '%s'\n", path);
            all_ok = false;
            continue;
        }

        if (!orb_fonts_load_buffer((orb_font_id_t)i, buf, (size_t)fsz)) {
            free(buf);
            fprintf(stderr, "sim_fonts: invalid LVGL binary font '%s'\n", path);
            all_ok = false;
            continue;
        }

        s_font_bufs[i]  = buf;
        s_font_sizes[i] = (size_t)fsz;
    }

    orb_fonts_apply_fallbacks();
    return all_ok && orb_fonts_is_ready();
}

void sim_fonts_shutdown(void)
{
    orb_fonts_deinit();
    for (int i = 0; i < ORB_FONT_ID_COUNT; i++) {
        free(s_font_bufs[i]);
        s_font_bufs[i]  = NULL;
        s_font_sizes[i] = 0;
    }
}

/* ---- Headless Verification Commands ---- */

static void trim_line_end(char *s)
{
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == '\n' || s[len - 1] == '\r')) {
        s[--len] = '\0';
    }
}

static const char *skip_cmd_token(const char *line)
{
    const char *p = line;
    while (*p && !isspace((unsigned char)*p)) p++;
    while (*p && isspace((unsigned char)*p)) p++;
    return p;
}

bool sim_fonts_handle_script(const char *cmd, const char *line)
{
    if (!cmd || !line) return false;

    if (strcmp(cmd, "font_moss") == 0) {
        char buf[512];
        snprintf(buf, sizeof(buf), "%s", skip_cmd_token(line));
        trim_line_end(buf);
        char *sep = strchr(buf, '|');
        const char *user_txt = buf;
        const char *bot_txt  = "";
        if (sep) {
            *sep = '\0';
            bot_txt = sep + 1;
        }
        orb_moss_push_state(ORB_MOSS_STATE_SPEAKING);
        orb_moss_push_emotion(ORB_MOSS_EMO_HAPPY, 0.8f);
        orb_moss_push_level(0.15f, 0.65f);
        orb_moss_push_user_text(user_txt, true);
        orb_moss_push_bot_text(bot_txt, true);
        return true;
    }

    if (strcmp(cmd, "font_meeting_seg") == 0) {
        const char *arg = skip_cmd_token(line);
        char seg_id[32] = "";
        char spk[16] = "";
        int consumed = 0;
        if (sscanf(arg, "%31s %15s %n", seg_id, spk, &consumed) >= 2 && consumed > 0) {
            char text[512];
            snprintf(text, sizeof(text), "%s", arg + consumed);
            trim_line_end(text);
            orb_meeting_push_state(ORB_MEETING_STATE_RECORDING);
            orb_meeting_push_segment(seg_id, text, spk, true, 0.0f, 5.0f);
        }
        return true;
    }

    if (strcmp(cmd, "font_meeting_sum") == 0) {
        char buf[1024];
        snprintf(buf, sizeof(buf), "%s", skip_cmd_token(line));
        trim_line_end(buf);
        char *parts[4] = {0};
        size_t n = 0;
        char *p = buf;
        while (n < 4) {
            parts[n++] = p;
            char *bar = strchr(p, '|');
            if (!bar) break;
            *bar = '\0';
            p = bar + 1;
        }
        if (n >= 2) {
            const char *bullets[3] = {
                n > 1 ? parts[1] : "",
                n > 2 ? parts[2] : "",
                n > 3 ? parts[3] : "",
            };
            orb_meeting_push_summary(parts[0], bullets, n - 1,
                                     "http://192.168.1.42/notes/20261203_1515");
        }
        return true;
    }

    if (strcmp(cmd, "font_check_fallback") == 0) {
        static const uint32_t test_cps[] = {
            0x55EF, /* 嗯 */
            0x561E, /* 嘞 */
            0x5457, /* 呗 */
            0x946B, /* 鑫 */
            0x5570, /* 啰 */
            0x5594, /* 喔 */
            0x7CCD, /* 糍 */
            0x762B, /* 瘫 */
        };
        const lv_font_t *fonts[] = {
            &orb_font_ui_20,
            &orb_font_ui_26,
            &orb_font_ui_36,
            &orb_font_display_76,
        };
        const char *names[] = { "ui_20", "ui_26", "ui_36", "display_76" };
        int ok = 0, total = 0;
        for (int fi = 0; fi < 4; fi++) {
            for (size_t ci = 0; ci < sizeof(test_cps) / sizeof(test_cps[0]); ci++) {
                lv_font_glyph_dsc_t g;
                memset(&g, 0, sizeof(g));
                bool found = lv_font_get_glyph_dsc(fonts[fi], &g, test_cps[ci], 0);
                bool resolved_20 = (g.resolved_font == &orb_font_ui_20);
                total++;
                if (found && !g.is_placeholder && g.box_w > 0 && g.box_h > 0) {
                    ok++;
                } else {
                    fprintf(stderr, "[sim_fonts] FALLBACK FAIL: font=%s U+%04X found=%d placeholder=%d\n",
                            names[fi], (unsigned)test_cps[ci], found ? 1 : 0, (int)g.is_placeholder);
                }
                if (fi > 0 && !resolved_20 && found && g.resolved_font != fonts[fi]) {
                    fprintf(stderr, "[sim_fonts] unexpected fallback target for %s U+%04X\n",
                            names[fi], (unsigned)test_cps[ci]);
                }
            }
        }
        printf("[sim_fonts] fallback check: %d/%d glyphs resolved with 0 placeholders (26/36/76 -> ui_20)\n",
               ok, total);
        return true;
    }

    return false;
}
