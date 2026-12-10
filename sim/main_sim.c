// Desktop simulator entry point: SDL window standing in for the 1024x600
// panel, then the same bring-up sequence as src/main.c minus board/display.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#include "lvgl.h"  // also pulls the SDL driver API (LV_USE_SDL)

#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "app/dash.h"
#include "app/jobs.h"
#include "board/display_flip.h"
#include "app/state.h"
#include "net/fw_client.h"
#include "net/settings.h"
#include "net/wifi.h"
#include "render/thr_preview.h"
#include "ui/pages/pages.h"
#include "ui/theme.h"
#include "ui/ui.h"

#include <dirent.h>
#include <string.h>

static const char *TAG = "sim";

static uint32_t tick_cb(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

// Self-screenshot: `touch <dir>/shot.req` (default dir "sim") and the next
// loop iteration dumps screen + top/sys layers as ARGB8888 raws and writes
// shot.done; sim/shot.py composites them into a PNG. Avoids macOS screen-
// recording permissions entirely.
static void maybe_snapshot(void)
{
    const char *dir = getenv("DWT_SIM_SHOT_DIR");
    if (dir == NULL) {
        dir = "sim";
    }
    char path[512];
    snprintf(path, sizeof(path), "%s/shot.req", dir);
    if (access(path, F_OK) != 0) {
        return;
    }
    unlink(path);

    lv_obj_t *layers[] = { lv_screen_active(), lv_layer_top(), lv_layer_sys() };
    for (int i = 0; i < 3; i++) {
        lv_draw_buf_t *buf = lv_snapshot_take(layers[i], LV_COLOR_FORMAT_ARGB8888);
        if (buf == NULL) {
            continue;
        }
        snprintf(path, sizeof(path), "%s/shot_layer%d.raw", dir, i);
        FILE *f = fopen(path, "wb");
        if (f != NULL) {
            uint32_t hdr[3] = { buf->header.w, buf->header.h, buf->header.stride };
            fwrite(hdr, sizeof(hdr), 1, f);
            fwrite(buf->data, 1, (size_t)buf->header.stride * buf->header.h, f);
            fclose(f);
        }
        lv_draw_buf_destroy(buf);
    }
    snprintf(path, sizeof(path), "%s/shot.done", dir);
    FILE *f = fopen(path, "w");
    if (f != NULL) {
        fclose(f);
    }
}

// DWT_SIM_PREVIEW_SELFTEST=<pattern.thr>: pull that pattern's tile at every
// size the UI asks for, dump each as a raw RGB565 next to the shot files, and
// exit. Exists because the 300 px path (Now Playing, the Browse detail
// overlay) is only reachable by tapping, so it would otherwise go unverified
// on a card-format change — and a format change is exactly when you want to
// see both sizes decoded. sim/check_tiles.py renders the dumps.
static int preview_selftest(const char *rel)
{
    if (thr_preview_init() != ESP_OK) {
        ESP_LOGE(TAG, "selftest: thr_preview_init failed");
        return 1;
    }
    const int sizes[] = { 160, 300 };  // CARD_PREVIEW_PX, DETAIL_SRC_PX
    const char *dir = getenv("DWT_SIM_SHOT_DIR");
    if (dir == NULL) {
        dir = "sim";
    }
    int rc = 0;
    for (int i = 0; i < 2; i++) {
        const lv_image_dsc_t *dsc = NULL;
        // Same corner each page uses: the grid sits on a card, the big
        // previews on the page background.
        uint16_t corner = ui_rgb565(sizes[i] == 160 ? th.surface : th.bg);
        esp_err_t err = thr_preview_get(rel, sizes[i], corner, &dsc);
        if (err != ESP_OK || dsc == NULL) {
            ESP_LOGE(TAG, "selftest: %s at %d -> %s", rel, sizes[i],
                     esp_err_to_name(err));
            rc = 1;
            continue;
        }
        char path[512];
        snprintf(path, sizeof(path), "%s/selftest_%d.raw", dir, sizes[i]);
        FILE *f = fopen(path, "wb");
        if (f != NULL) {
            fwrite(dsc->data, 1, dsc->data_size, f);
            fclose(f);
        }
        ESP_LOGI(TAG, "selftest: %s at %d -> %ux%u, %u B -> %s", rel, sizes[i],
                 (unsigned)dsc->header.w, (unsigned)dsc->header.h,
                 (unsigned)dsc->data_size, path);
        thr_preview_release(dsc);
    }
    return rc;
}

// Fork: the Home dashboard without a Manager or an HTTP server. Any
// "dash-*.req" file in the shot dir is fed to the model in name order, as if
// it had arrived on /dwm/dash (a layout: "tiles" is a list),
// /dwm/dash/values ("tiles" is an object) or /dwm/alert (no "tiles"), then
// deleted. The Manager repo's
// sim/fake_panel.py --relay <dir> writes exactly these, so a real Manager can
// drive the sim end to end.
static int dash_req_cmp(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

static void maybe_dash(const char *dir)
{
    DIR *d = opendir(dir);
    if (d == NULL) {
        return;
    }
    char *names[32];
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL && n < 32) {
        size_t len = strlen(e->d_name);
        if (strncmp(e->d_name, "dash-", 5) == 0 && len > 9 && strcmp(e->d_name + len - 4, ".req") == 0) {
            names[n++] = strdup(e->d_name);
        }
    }
    closedir(d);
    qsort(names, (size_t)n, sizeof(names[0]), dash_req_cmp);
    for (int i = 0; i < n; i++) {
        char path[512];
        snprintf(path, sizeof(path), "%s/%s", dir, names[i]);
        free(names[i]);
        FILE *f = fopen(path, "rb");
        if (f == NULL) {
            continue;
        }
        char *buf = malloc(256 * 1024);
        size_t len = buf != NULL ? fread(buf, 1, 256 * 1024 - 1, f) : 0;
        fclose(f);
        unlink(path);
        if (buf == NULL) {
            continue;
        }
        buf[len] = '\0';
        cJSON *root = cJSON_Parse(buf);
        free(buf);
        const cJSON *tiles = cJSON_GetObjectItemCaseSensitive(root, "tiles");
        if (tiles == NULL && root != NULL) {
            // an alert body (/dwm/alert), or {"clear": true}
            alert_t a;
            char err[96] = "";
            if (alert_parse(root, &a, err, sizeof(err)) == 0) {
                if (a.id[0] != '\0') {
                    page_home_alert_show(&a);
                } else {
                    page_home_alert_clear();
                }
                ESP_LOGI(TAG, "dash: alert %s", a.id[0] ? a.id : "(clear)");
            } else {
                ESP_LOGW(TAG, "dash: alert refused: %s", err);
            }
        } else if (cJSON_IsArray(tiles)) {
            char err[96] = "";
            if (dash_apply_layout(root, err, sizeof(err)) == 0) {
                page_home_changed();
                ui_navigate_to(UI_TAB_HOME);
                ESP_LOGI(TAG, "dash: layout rev %d, %d tiles", dash_model()->rev, dash_model()->count);
            } else {
                ESP_LOGW(TAG, "dash: layout refused: %s", err);
            }
        } else {
            int rc = dash_apply_values(root);
            if (rc == 200) {
                page_home_changed();
            }
            ESP_LOGI(TAG, "dash: values -> %d", rc);
        }
        cJSON_Delete(root);
    }
}

// Scripted touch: "<x> <y> <ms>" in <shot dir>/tap.req presses there for ms
// (long enough and it is a long press), for checking taps headless.
static int32_t s_tap_x, s_tap_y;
static uint32_t s_tap_until;

static void script_read(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;
    int32_t x = s_tap_x, y = s_tap_y;  // raw panel coordinates, as the GT911 gives them
    lv_display_t *d = lv_display_get_default();
    display_flip_point(&x, &y, lv_display_get_horizontal_resolution(d), lv_display_get_vertical_resolution(d));
    data->point.x = x;
    data->point.y = y;
    data->state = (s_tap_until != 0 && (int32_t)(s_tap_until - lv_tick_get()) > 0) ? LV_INDEV_STATE_PRESSED
                                                                                  : LV_INDEV_STATE_RELEASED;
}

static void maybe_tap(const char *dir)
{
    char path[512];
    snprintf(path, sizeof(path), "%s/tap.req", dir);
    FILE *f = fopen(path, "r");
    if (f == NULL) {
        return;
    }
    int x = 0, y = 0, ms = 0;
    if (fscanf(f, "%d %d %d", &x, &y, &ms) == 3) {
        s_tap_x = x;
        s_tap_y = y;
        s_tap_until = lv_tick_get() + (uint32_t)ms;
    }
    fclose(f);
    unlink(path);
}

// "fb.req" in the shot dir: write the next frame exactly as it goes to the
// panel (after upside-down mode has turned it) to fb.raw, unlike shot.req's
// snapshots, which LVGL renders separately. RGB565, header w, h, stride.
static bool s_fb_want;

static void fb_dump(lv_event_t *e)
{
    if (!s_fb_want) {
        return;
    }
    s_fb_want = false;
    lv_display_t *d = lv_event_get_user_data(e);
    lv_draw_buf_t *buf = lv_display_get_buf_active(d);
    const char *dir = getenv("DWT_SIM_SHOT_DIR");
    char path[512];
    snprintf(path, sizeof(path), "%s/fb.raw", dir != NULL ? dir : "sim");
    FILE *f = fopen(path, "wb");
    if (f != NULL && buf != NULL) {
        uint32_t hdr[3] = {buf->header.w, buf->header.h, buf->header.stride};
        fwrite(hdr, sizeof(hdr), 1, f);
        fwrite(buf->data, 1, (size_t)buf->header.stride * buf->header.h, f);
    }
    if (f != NULL) {
        fclose(f);
    }
}

static void maybe_fb(const char *dir, lv_display_t *disp)
{
    char path[512];
    snprintf(path, sizeof(path), "%s/fb.req", dir);
    if (access(path, F_OK) == 0) {
        unlink(path);
        s_fb_want = true;
        lv_obj_invalidate(lv_display_get_screen_active(disp));  // so a frame comes
    }
}

// Panel geometry, mirroring src/board/board.h (the sim does not compile
// src/board/, so the two numbers are duplicated rather than included). Switch
// with cmake -DDWT_BOARD=7.
#if defined(BOARD_PANEL_800X480)
#define SIM_H_RES 800
#define SIM_V_RES 480
#else
#define SIM_H_RES 1024
#define SIM_V_RES 600
#endif

int main(void)
{
    lv_init();
    lv_tick_set_cb(tick_cb);

    lv_display_t *disp = lv_sdl_window_create(SIM_H_RES, SIM_V_RES);
    lv_sdl_window_set_title(disp, "dune-weaver-touch sim");
    const char *zoom = getenv("DWT_SIM_ZOOM");
    if (zoom != NULL) {
        lv_sdl_window_set_zoom(disp, (uint8_t)atoi(zoom));
    }
    lv_sdl_mouse_create();
    lv_sdl_mousewheel_create();
    lv_sdl_keyboard_create();

    // Same order as app_main() in src/main.c.
    ESP_ERROR_CHECK(settings_init());

    // Same order as app_main(): pages submit jobs from their create().
    ESP_ERROR_CHECK(jobs_init());
    ESP_ERROR_CHECK(fw_client_init());
    if (thr_preview_init() != ESP_OK) {
        ESP_LOGW(TAG, "preview cache unavailable");
    }

    lvgl_port_lock(0);
    theme_init();
    theme_set_dark(settings_get()->dark_mode);
    display_flip_attach(disp);  // fork: as display.c does on the panel
    lv_display_add_event_cb(disp, fb_dump, LV_EVENT_FLUSH_FINISH, disp);
    display_flip_set(settings_get()->flip_180 || getenv("DWT_SIM_FLIP") != NULL);
    const char *selftest = getenv("DWT_SIM_PREVIEW_SELFTEST");
    if (selftest != NULL) {
        int rc = preview_selftest(selftest);  // needs the theme, not the UI
        lvgl_port_unlock();
        return rc;
    }
    ui_init();
    lv_indev_t *script = lv_indev_create();
    lv_indev_set_type(script, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(script, script_read);
    lvgl_port_unlock();
    const char *req_dir = getenv("DWT_SIM_SHOT_DIR");
    if (req_dir == NULL) {
        req_dir = "sim";
    }

    ESP_ERROR_CHECK(wifi_init());
    state_init();

    ESP_LOGI(TAG, "dune-weaver-touch sim up (tables via DWT_SIM_TABLES, "
                  "default DWSIM=http://127.0.0.1:8080)");

    while (true) {
        lvgl_port_lock(0);
        maybe_dash(req_dir);
        maybe_fb(req_dir, disp);
        maybe_tap(req_dir);
        uint32_t wait_ms = lv_timer_handler();
        maybe_snapshot();
        lvgl_port_unlock();
        if (wait_ms == LV_NO_TIMER_READY || wait_ms > 20) {
            wait_ms = 20;  // stay responsive to input + background publishes
        }
        usleep(wait_ms * 1000);
    }
    return 0;
}
