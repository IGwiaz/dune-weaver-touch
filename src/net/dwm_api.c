// Dune Weaver Manager API (fork addition). See dwm_api.h for the routes.
//
// Runs in the httpd task (8 KB stack): buffers live on the heap. SD access is
// plain stdio on the FAT mount, which ESP-IDF builds reentrant, so it can run
// beside the jobs task's tile reads. Writes go to "<name>.tmp" first and are
// renamed into place, so Browse never reads half a tile or half a manifest.
#include "net/dwm_api.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "app/alert_msg.h"
#include "app/dash.h"
#include "board/display_flip.h"
#include "board/sdcard.h"
#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "esp_vfs_fat.h"
#include "net/ota.h"
#include "net/settings.h"
#include "render/thr_preview.h"
#include "sdkconfig.h"
#include "ui/pages/pages.h"

static const char *TAG = "dwm";

#define PREVIEW_BYTES 45000            // 300x300, 4 bits per pixel: thr_preview.c's only format
#define MANIFEST_MAX (1024 * 1024)     // a 10,000-pattern manifest is ~400 KB
#define IO_BUF 4096
#define REL_MAX 160
#define PATH_LEN (REL_MAX + 32)        // "/sdcard/previews/" + a name of up to 120
#define MANIFEST_REL "patterns.json"
#define DASH_MAX (64 * 1024)          // a full 16-tile layout is ~6 KB
#define PREVIEW_DIR SDCARD_MOUNT "/previews"

#if defined(BOARD_CROWPANEL_ADV_5)
#define DWM_BOARD "crowpanel-adv-5"
#elif defined(BOARD_CROWPANEL_7)
#define DWM_BOARD "crowpanel-7"
#elif defined(BOARD_PANEL_800X480)
#define DWM_BOARD "waveshare-800x480"
#else
#define DWM_BOARD "waveshare-5b"
#endif

// ------------------------------------------------------------------ helpers

static esp_err_t reply(httpd_req_t *req, const char *status_line, cJSON *body)
{
    char *text = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    httpd_resp_set_status(req, status_line);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_sendstr(req, text != NULL ? text : "{}");
    free(text);
    return err;
}

static esp_err_t fail(httpd_req_t *req, const char *status_line, const char *msg)
{
    ESP_LOGW(TAG, "%s %s: %s", status_line, req->uri, msg);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", false);
    cJSON_AddStringToObject(o, "error", msg);
    return reply(req, status_line, o);
}

static int hexval(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    c = (char)tolower((unsigned char)c);
    return (c >= 'a' && c <= 'f') ? c - 'a' + 10 : -1;
}

// In-place percent-decoding ('+' is a space, as in a form query).
static bool url_decode(char *s)
{
    char *out = s;
    for (char *p = s; *p != '\0'; p++) {
        if (*p == '%') {
            int hi = hexval(p[1]), lo = hi >= 0 ? hexval(p[2]) : -1;
            if (hi < 0 || lo < 0) {
                return false;
            }
            *out++ = (char)(hi * 16 + lo);
            p += 2;
        } else {
            *out++ = (*p == '+') ? ' ' : *p;
        }
    }
    *out = '\0';
    return true;
}

typedef enum { TARGET_NONE, TARGET_MANIFEST, TARGET_PREVIEW } target_t;

// "?path=..." -> the absolute path on the card, or TARGET_NONE when it names
// anything but the manifest or one tile.
static target_t target_from_query(httpd_req_t *req, char *abs, size_t abs_len)
{
    char query[REL_MAX * 3 + 16];
    char rel[REL_MAX * 3 + 1];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
        httpd_query_key_value(query, "path", rel, sizeof(rel)) != ESP_OK || !url_decode(rel)) {
        return TARGET_NONE;
    }
    if (strcmp(rel, MANIFEST_REL) == 0) {
        snprintf(abs, abs_len, SDCARD_MOUNT "/" MANIFEST_REL);
        return TARGET_MANIFEST;
    }
    if (strncmp(rel, "previews/", 9) != 0) {
        return TARGET_NONE;
    }
    const char *name = rel + 9;
    size_t n = strlen(name);
    // one plain file name: no folders, no "..", no hidden or temp names
    if (n < 5 || n > 120 || name[0] == '.' || strchr(name, '/') != NULL ||
        strchr(name, '\\') != NULL || strstr(name, "..") != NULL ||
        strcmp(name + n - 4, ".bin") != 0) {
        return TARGET_NONE;
    }
    for (const char *p = name; *p != '\0'; p++) {
        if ((unsigned char)*p < 0x20 || strchr(":*?\"<>|", *p) != NULL) {
            return TARGET_NONE;  // not allowed in a FAT name
        }
    }
    int w = snprintf(abs, abs_len, PREVIEW_DIR "/%.120s", name);  // n <= 120, checked above
    if (w < 0 || (size_t)w >= abs_len) {
        return TARGET_NONE;
    }
    // the panel looks tiles up by lowercased name (thr_preview.c sd_preview_path)
    for (char *p = abs + strlen(PREVIEW_DIR) + 1; *p != '\0'; p++) {
        *p = (char)tolower((unsigned char)*p);
    }
    return TARGET_PREVIEW;
}

static bool card_ready(void)
{
    return sdcard_mounted() || sdcard_mount() == ESP_OK;
}

// Receive exactly req->content_len bytes into `dst` (heap, PSRAM is fine).
static bool recv_all(httpd_req_t *req, uint8_t *dst, size_t len)
{
    size_t got = 0;
    int timeouts = 0;
    while (got < len) {
        size_t want = len - got;
        int r = httpd_req_recv(req, (char *)dst + got, want > IO_BUF ? IO_BUF : want);
        if (r == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts <= 3) {
            continue;
        }
        if (r <= 0) {
            return false;
        }
        got += (size_t)r;
    }
    return true;
}

// Write `data` to `path` via "<path>.tmp" + rename, so a reader never sees a
// partial file. FAT's rename will not replace, hence the unlink between.
static bool write_atomic(const char *path, const uint8_t *data, size_t len)
{
    char tmp[PATH_LEN + 8];             // room for any path plus ".tmp"
    int w = snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    if (w < 0 || (size_t)w >= sizeof(tmp)) {
        return false;
    }
    FILE *f = fopen(tmp, "wb");
    if (f == NULL) {
        ESP_LOGE(TAG, "open %s: errno %d", tmp, errno);
        return false;
    }
    bool ok = fwrite(data, 1, len, f) == len;
    ok = (fflush(f) == 0) && ok;
    ok = (fsync(fileno(f)) == 0) && ok;
    ok = (fclose(f) == 0) && ok;
    if (!ok) {
        unlink(tmp);
        return false;
    }
    unlink(path);
    if (rename(tmp, path) != 0) {
        ESP_LOGE(TAG, "rename %s: errno %d", tmp, errno);
        unlink(tmp);
        return false;
    }
    return true;
}

// ------------------------------------------------------------------ routes

static esp_err_t info_get(httpd_req_t *req)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", true);
    cJSON_AddNumberToObject(o, "api", DWM_API_VERSION);
    cJSON_AddStringToObject(o, "fw", ota_version());
    cJSON_AddStringToObject(o, "board", DWM_BOARD);
    bool card = card_ready();
    cJSON_AddBoolToObject(o, "card", card);
    struct stat st = {0};
    bool manifest = card && stat(SDCARD_MOUNT "/" MANIFEST_REL, &st) == 0;
    cJSON_AddBoolToObject(o, "manifest", manifest);
    cJSON_AddNumberToObject(o, "manifest_bytes", manifest ? (double)st.st_size : 0);
    uint64_t total = 0, free_b = 0;
    if (card && esp_vfs_fat_info(SDCARD_MOUNT, &total, &free_b) == ESP_OK) {
        cJSON_AddNumberToObject(o, "card_total", (double)total);
        cJSON_AddNumberToObject(o, "card_free", (double)free_b);
    }
    cJSON_AddNumberToObject(o, "heap_free", (double)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    // The dashboard this panel holds (-1: none, or a stale one it wants resent).
    // Plain int reads without the LVGL lock: a torn view only costs a resend.
    const dash_t *d = dash_model();
    cJSON_AddNumberToObject(o, "dash_rev", d->loaded && !d->restored ? d->rev : -1);
    cJSON_AddNumberToObject(o, "dash_tiles", d->loaded ? d->count : 0);
    cJSON_AddBoolToObject(o, "flip", display_flip_get());
    cJSON_AddNumberToObject(o, "home_after", settings_get()->home_after_s);
    const char *showing = page_home_alert_id();  // a torn read costs nothing: the Manager resends
    if (showing[0] != '\0') {
        cJSON_AddStringToObject(o, "alert", showing);
    } else {
        cJSON_AddNullToObject(o, "alert");
    }
    return reply(req, "200 OK", o);
}

// Every tile name on the card, streamed: {"ok":true,"files":["a.thr.bin",...]}
static esp_err_t list_get(httpd_req_t *req)
{
    if (!card_ready()) {
        return fail(req, "503 Service Unavailable", "no card");
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    DIR *d = opendir(PREVIEW_DIR);
    httpd_resp_sendstr_chunk(req, "{\"ok\":true,\"files\":[");
    if (d != NULL) {
        char *chunk = malloc(IO_BUF);
        size_t used = 0;
        bool first = true;
        struct dirent *e;
        while (chunk != NULL && (e = readdir(d)) != NULL) {
            size_t n = strlen(e->d_name);
            if (e->d_type == DT_DIR || n < 5 || strcmp(e->d_name + n - 4, ".bin") != 0) {
                continue;
            }
            cJSON *s = cJSON_CreateString(e->d_name);
            char *q = cJSON_PrintUnformatted(s);
            cJSON_Delete(s);
            if (q == NULL) {
                continue;
            }
            size_t qn = strlen(q);
            if (used + qn + 2 > IO_BUF) {
                httpd_resp_send_chunk(req, chunk, (ssize_t)used);
                used = 0;
            }
            if (!first) {
                chunk[used++] = ',';
            }
            memcpy(chunk + used, q, qn);
            used += qn;
            first = false;
            free(q);
        }
        if (chunk != NULL && used > 0) {
            httpd_resp_send_chunk(req, chunk, (ssize_t)used);
        }
        free(chunk);
        closedir(d);
    }
    httpd_resp_sendstr_chunk(req, "]}");
    return httpd_resp_send_chunk(req, NULL, 0);
}

static esp_err_t file_post(httpd_req_t *req)
{
    char path[PATH_LEN];
    target_t t = target_from_query(req, path, sizeof(path));
    if (t == TARGET_NONE) {
        return fail(req, "400 Bad Request", "path must be patterns.json or previews/<name>.bin");
    }
    size_t len = req->content_len;
    if (t == TARGET_PREVIEW && len != PREVIEW_BYTES) {
        return fail(req, "400 Bad Request", "a preview must be exactly 45000 bytes");
    }
    if (t == TARGET_MANIFEST && (len < 2 || len > MANIFEST_MAX)) {
        return fail(req, "400 Bad Request", "manifest size out of range");
    }
    if (!card_ready()) {
        return fail(req, "503 Service Unavailable", "no card");
    }
    uint8_t *buf = heap_caps_malloc(len + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        buf = malloc(len + 1);
    }
    if (buf == NULL) {
        return fail(req, "503 Service Unavailable", "out of memory");
    }
    if (!recv_all(req, buf, len)) {
        free(buf);
        return fail(req, "408 Request Timeout", "upload cut short");
    }
    if (t == TARGET_MANIFEST) {
        // A broken manifest would empty Browse: only a JSON array of strings goes in.
        buf[len] = '\0';
        cJSON *arr = cJSON_ParseWithLength((const char *)buf, len);
        bool good = cJSON_IsArray(arr);
        const cJSON *it;
        cJSON_ArrayForEach(it, arr)
        {
            good = good && cJSON_IsString(it);
        }
        cJSON_Delete(arr);
        if (!good) {
            free(buf);
            return fail(req, "400 Bad Request", "manifest must be a JSON array of paths");
        }
    } else {
        mkdir(PREVIEW_DIR, 0775);  // EEXIST is fine
    }
    bool ok = write_atomic(path, buf, len);
    free(buf);
    if (!ok) {
        return fail(req, "500 Internal Server Error", "could not write to the card");
    }
    ESP_LOGI(TAG, "wrote %s (%u B)", path, (unsigned)len);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", true);
    cJSON_AddNumberToObject(o, "bytes", (double)len);
    return reply(req, "200 OK", o);
}

static esp_err_t file_delete(httpd_req_t *req)
{
    char path[PATH_LEN];
    if (target_from_query(req, path, sizeof(path)) == TARGET_NONE) {
        return fail(req, "400 Bad Request", "path must be patterns.json or previews/<name>.bin");
    }
    if (!card_ready()) {
        return fail(req, "503 Service Unavailable", "no card");
    }
    bool gone = unlink(path) == 0;
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", true);
    cJSON_AddBoolToObject(o, "deleted", gone);
    return reply(req, "200 OK", o);
}

static esp_err_t reload_post(httpd_req_t *req)
{
    // Tiles cached in RAM may be stale, and a tile missing at the last look is
    // remembered as missing for good: drop both, then rebuild the list.
    thr_preview_clear_ram();
    bool reloaded = false;
    if (lvgl_port_lock(2000)) {
        page_browse_reload();
        lvgl_port_unlock();
        reloaded = true;
    }
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", true);
    cJSON_AddBoolToObject(o, "reloaded", reloaded);
    return reply(req, "200 OK", o);
}

// Body of a dashboard POST, parsed. NULL after a reply has been sent.
static cJSON *recv_json(httpd_req_t *req, char **raw)
{
    size_t len = req->content_len;
    if (len < 2 || len > DASH_MAX) {
        fail(req, "400 Bad Request", "body size out of range");
        return NULL;
    }
    char *buf = heap_caps_malloc(len + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        buf = malloc(len + 1);
    }
    if (buf == NULL) {
        fail(req, "503 Service Unavailable", "out of memory");
        return NULL;
    }
    if (!recv_all(req, (uint8_t *)buf, len)) {
        free(buf);
        fail(req, "408 Request Timeout", "upload cut short");
        return NULL;
    }
    buf[len] = '\0';
    cJSON *root = cJSON_ParseWithLength(buf, len);
    if (root == NULL) {
        free(buf);
        fail(req, "400 Bad Request", "not JSON");
        return NULL;
    }
    if (raw != NULL) {
        *raw = buf;
    } else {
        free(buf);
    }
    return root;
}

// The whole dashboard: replace it, draw it, keep it on the card.
static esp_err_t dash_post(httpd_req_t *req)
{
    char *raw = NULL;
    cJSON *root = recv_json(req, &raw);
    if (root == NULL) {
        return ESP_OK;
    }
    char err[96] = "";
    int rc = -1;
    if (!lvgl_port_lock(2000)) {
        snprintf(err, sizeof(err), "the screen is busy");
        rc = -2;
    } else {
        rc = dash_apply_layout(root, err, sizeof(err));
        if (rc == 0) {
            page_home_changed();
        }
        lvgl_port_unlock();
    }
    cJSON_Delete(root);
    if (rc != 0) {
        free(raw);
        return fail(req, rc == -2 ? "503 Service Unavailable" : "400 Bad Request", err);
    }
    // Best effort: without a card the dashboard still works, it just waits
    // for the Manager after a restart instead of drawing the last one at once.
    bool saved = card_ready() && write_atomic(SDCARD_MOUNT "/" DASH_FILE_REL, (const uint8_t *)raw,
                                              strlen(raw));
    free(raw);
    const dash_t *d = dash_model();
    ESP_LOGI(TAG, "dashboard rev %d: %d tiles%s", d->rev, d->count, saved ? "" : " (not saved: no card)");
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", true);
    cJSON_AddNumberToObject(o, "rev", d->rev);
    cJSON_AddBoolToObject(o, "saved", saved);
    return reply(req, "200 OK", o);
}

// Some tiles changed (or nothing did: an empty update is the Manager's
// heartbeat). 409 tells it to send the whole layout instead.
static esp_err_t dash_values_post(httpd_req_t *req)
{
    cJSON *root = recv_json(req, NULL);
    if (root == NULL) {
        return ESP_OK;
    }
    if (!lvgl_port_lock(2000)) {
        cJSON_Delete(root);
        return fail(req, "503 Service Unavailable", "the screen is busy");
    }
    int rc = dash_apply_values(root);
    if (rc == 200) {
        page_home_changed();
    }
    int rev = dash_model()->rev;
    lvgl_port_unlock();
    cJSON_Delete(root);
    if (rc == 409) {
        return fail(req, "409 Conflict", "send the whole dashboard");
    }
    if (rc != 200) {
        return fail(req, "400 Bad Request", "expected {rev, tiles: {id: values}}");
    }
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", true);
    cJSON_AddNumberToObject(o, "rev", rev);
    return reply(req, "200 OK", o);
}

// The panel's own screen settings, from the Manager's Devices page:
// {"flip": bool} (upside-down mode) and/or {"home_after": seconds} (back to
// Home after that long untouched, 0 = never). Applied at once and kept,
// exactly as Control's own switch and chips do it.
static esp_err_t screen_post(httpd_req_t *req)
{
    cJSON *root = recv_json(req, NULL);
    if (root == NULL) {
        return ESP_OK;
    }
    const cJSON *f = cJSON_GetObjectItemCaseSensitive(root, "flip");
    const cJSON *h = cJSON_GetObjectItemCaseSensitive(root, "home_after");
    bool has_flip = cJSON_IsBool(f), on = cJSON_IsTrue(f);
    bool has_home = cJSON_IsNumber(h) && h->valuedouble >= 0 && h->valuedouble <= 86400;
    int home = has_home ? h->valueint : 0;
    bool bad = (f != NULL && !has_flip) || (h != NULL && !has_home) || (!has_flip && !has_home);
    cJSON_Delete(root);
    if (bad) {
        return fail(req, "400 Bad Request", "expected {\"flip\": true or false} and/or {\"home_after\": 0-86400}");
    }
    if (!lvgl_port_lock(2000)) {
        return fail(req, "503 Service Unavailable", "the screen is busy");
    }
    if (has_flip) {
        settings_get()->flip_180 = on;
        display_flip_set(on);
    }
    if (has_home) {
        settings_get()->home_after_s = (uint32_t)home;
        page_control_home_after_changed();
    }
    bool now = display_flip_get();
    uint32_t home_now = settings_get()->home_after_s;
    lvgl_port_unlock();
    esp_err_t err = settings_save();  // NVS: fine off the LVGL task (CLAUDE.md, XIP from PSRAM)
    ESP_LOGI(TAG, "screen: upside down %s, home after %us%s", now ? "on" : "off", (unsigned)home_now,
             err == ESP_OK ? "" : " (not saved)");
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", true);
    cJSON_AddBoolToObject(o, "flip", now);
    cJSON_AddNumberToObject(o, "home_after", home_now);
    cJSON_AddBoolToObject(o, "saved", err == ESP_OK);
    return reply(req, "200 OK", o);
}

// An alert over everything (app/alert_msg.h), or {"clear": true}.
static esp_err_t alert_post(httpd_req_t *req)
{
    cJSON *root = recv_json(req, NULL);
    if (root == NULL) {
        return ESP_OK;
    }
    alert_t *a = malloc(sizeof(*a));  // ~600 B: not on the 8 KB httpd stack
    if (a == NULL) {
        cJSON_Delete(root);
        return fail(req, "503 Service Unavailable", "out of memory");
    }
    char err[96] = "";
    int rc = alert_parse(root, a, err, sizeof(err));
    cJSON_Delete(root);
    if (rc != 0) {
        free(a);
        return fail(req, "400 Bad Request", err);
    }
    if (!lvgl_port_lock(2000)) {
        free(a);
        return fail(req, "503 Service Unavailable", "the screen is busy");
    }
    if (a->id[0] != '\0') {
        page_home_alert_show(a);
    } else {
        page_home_alert_clear();
    }
    lvgl_port_unlock();
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", true);
    if (a->id[0] != '\0') {
        cJSON_AddStringToObject(o, "showing", a->id);
    } else {
        cJSON_AddNullToObject(o, "showing");
    }
    free(a);
    return reply(req, "200 OK", o);
}

// ------------------------------------------------------------------ public

esp_err_t dwm_api_register(httpd_handle_t server)
{
    const httpd_uri_t routes[DWM_API_HANDLERS] = {
        {.uri = "/dwm/info", .method = HTTP_GET, .handler = info_get},
        {.uri = "/dwm/list", .method = HTTP_GET, .handler = list_get},
        {.uri = "/dwm/file", .method = HTTP_POST, .handler = file_post},
        {.uri = "/dwm/file", .method = HTTP_DELETE, .handler = file_delete},
        {.uri = "/dwm/reload", .method = HTTP_POST, .handler = reload_post},
        {.uri = "/dwm/dash", .method = HTTP_POST, .handler = dash_post},
        {.uri = "/dwm/dash/values", .method = HTTP_POST, .handler = dash_values_post},
        {.uri = "/dwm/screen", .method = HTTP_POST, .handler = screen_post},
        {.uri = "/dwm/alert", .method = HTTP_POST, .handler = alert_post},
    };
    for (int i = 0; i < DWM_API_HANDLERS; i++) {
        esp_err_t err = httpd_register_uri_handler(server, &routes[i]);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "register %s: %s", routes[i].uri, esp_err_to_name(err));
            return err;
        }
    }
    ESP_LOGI(TAG, "Dune Weaver Manager API v%d on /dwm/", DWM_API_VERSION);
    return ESP_OK;
}
