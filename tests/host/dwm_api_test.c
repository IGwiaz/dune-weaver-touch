// Host test for src/net/dwm_api.c (fork). Runs the real handlers against a
// fake HTTP server and a temp folder standing in for the TF card:
//
//   tests/host/run.sh
//
// It checks what the panel accepts and refuses, and what lands on the card.
#include <dirent.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include "esp_http_server.h"
#include "esp_vfs_fat.h"
#include "app/alert_msg.h"
#include "app/dash.h"
#include "board/display_flip.h"
#include "net/settings.h"
#include "net/dwm_api.h"

// ------------------------------------------------------------ fake server
static httpd_uri_t s_routes[16];
static int s_nroutes;
static const char *s_body;
static size_t s_body_len, s_body_pos;
static char s_resp[1 << 16];
static size_t s_resp_len;
static char s_status[64];
static int s_reloads, s_cache_clears;

esp_err_t httpd_register_uri_handler(httpd_handle_t h, const httpd_uri_t *u)
{
    (void)h;
    s_routes[s_nroutes++] = *u;
    return ESP_OK;
}

int httpd_req_recv(httpd_req_t *r, char *buf, size_t len)
{
    (void)r;
    size_t left = s_body_len - s_body_pos;
    size_t n = len < left ? len : left;
    if (n > 700) {
        n = 700;  // arrive in pieces, as over WiFi
    }
    memcpy(buf, s_body + s_body_pos, n);
    s_body_pos += n;
    return (int)n;
}

esp_err_t httpd_req_get_url_query_str(httpd_req_t *r, char *buf, size_t len)
{
    const char *q = strchr(r->uri, '?');
    if (q == NULL) {
        return ESP_ERR_NOT_FOUND;
    }
    if (strlen(q + 1) >= len) {
        return ESP_FAIL;
    }
    strcpy(buf, q + 1);
    return ESP_OK;
}

esp_err_t httpd_query_key_value(const char *qry, const char *key, char *val, size_t size)
{
    size_t klen = strlen(key);
    for (const char *p = qry; p != NULL && *p != '\0';) {
        const char *amp = strchr(p, '&');
        size_t plen = amp != NULL ? (size_t)(amp - p) : strlen(p);
        if (plen > klen && strncmp(p, key, klen) == 0 && p[klen] == '=') {
            size_t vlen = plen - klen - 1;
            if (vlen >= size) {
                return ESP_FAIL;
            }
            memcpy(val, p + klen + 1, vlen);
            val[vlen] = '\0';
            return ESP_OK;
        }
        p = amp != NULL ? amp + 1 : NULL;
    }
    return ESP_ERR_NOT_FOUND;
}

esp_err_t httpd_resp_send_chunk(httpd_req_t *r, const char *buf, ssize_t len)
{
    (void)r;
    if (buf == NULL) {
        return ESP_OK;
    }
    size_t n = len < 0 ? strlen(buf) : (size_t)len;
    memcpy(s_resp + s_resp_len, buf, n);
    s_resp_len += n;
    s_resp[s_resp_len] = '\0';
    return ESP_OK;
}
esp_err_t httpd_resp_send(httpd_req_t *r, const char *buf, ssize_t len) { return httpd_resp_send_chunk(r, buf, len); }
esp_err_t httpd_resp_set_status(httpd_req_t *r, const char *s) { (void)r; snprintf(s_status, sizeof(s_status), "%s", s); return ESP_OK; }
esp_err_t httpd_resp_set_type(httpd_req_t *r, const char *t) { (void)r; (void)t; return ESP_OK; }
esp_err_t httpd_resp_set_hdr(httpd_req_t *r, const char *f, const char *v) { (void)r; (void)f; (void)v; return ESP_OK; }

// ------------------------------------------------------------ fake device
esp_err_t sdcard_mount(void) { return ESP_OK; }
bool sdcard_mounted(void) { return true; }
void thr_preview_clear_ram(void) { s_cache_clears++; }
bool lvgl_port_lock(uint32_t t) { (void)t; return true; }
void lvgl_port_unlock(void) {}
void page_browse_reload(void) { s_reloads++; }
static int s_home_changes;
static bool s_flip, s_flip_saved;
static app_settings_t s_settings;
app_settings_t *settings_get(void) { return &s_settings; }
esp_err_t settings_save(void) { s_flip_saved = s_settings.flip_180; return ESP_OK; }
void display_flip_set(bool on) { s_flip = on; }
static alert_t s_shown;
static int s_alert_shows, s_alert_clears, s_home_chip_syncs;
void page_home_alert_show(const alert_t *a) { s_shown = *a; s_alert_shows++; }
void page_home_alert_clear(void) { s_shown.id[0] = '\0'; s_alert_clears++; }
const char *page_home_alert_id(void) { return s_shown.id; }
void page_control_home_after_changed(void) { s_home_chip_syncs++; }
bool display_flip_get(void) { return s_flip; }
void page_home_changed(void)
{
    bool all;
    dash_take_dirty(&all);
    s_home_changes++;
}
const char *ota_version(void) { return "0.1.7.1"; }
esp_err_t esp_vfs_fat_info(const char *base, uint64_t *total, uint64_t *free_b)
{
    struct statvfs v;
    if (statvfs(base, &v) != 0) {
        return ESP_FAIL;
    }
    *total = (uint64_t)v.f_blocks * v.f_frsize;
    *free_b = (uint64_t)v.f_bavail * v.f_frsize;
    return ESP_OK;
}

// ------------------------------------------------------------ helpers
static int s_fail;

static void check(bool ok, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    printf("%s ", ok ? "ok  " : "FAIL");
    vprintf(fmt, ap);
    printf("\n");
    va_end(ap);
    if (!ok) {
        s_fail++;
    }
}

static int call(int method, const char *uri, const char *body, size_t len)
{
    char base[600];
    snprintf(base, sizeof(base), "%s", uri);
    char *q = strchr(base, '?');
    if (q != NULL) {
        *q = '\0';
    }
    httpd_req_t *r = calloc(1, sizeof(httpd_req_t));
    snprintf((char *)r->uri, sizeof(r->uri), "%s", uri);
    r->method = method;
    r->content_len = len;
    s_body = body;
    s_body_len = len;
    s_body_pos = 0;
    s_resp_len = 0;
    s_resp[0] = '\0';
    strcpy(s_status, "200 OK");
    for (int i = 0; i < s_nroutes; i++) {
        if ((int)s_routes[i].method == method && strcmp(s_routes[i].uri, base) == 0) {
            s_routes[i].handler(r);
            free(r);
            return atoi(s_status);
        }
    }
    free(r);
    return 404;
}

static long file_size(const char *rel)
{
    char p[512];
    snprintf(p, sizeof(p), "%s/%s", SDCARD_MOUNT, rel);
    struct stat st;
    return stat(p, &st) == 0 ? (long)st.st_size : -1;
}

int main(void)
{
    esp_err_t reg = dwm_api_register(NULL);
    check(reg == ESP_OK && s_nroutes == DWM_API_HANDLERS, "registers %d routes", s_nroutes);

    int code = call(HTTP_GET, "/dwm/info", NULL, 0);
    check(code == 200 && strstr(s_resp, "\"api\":4") && strstr(s_resp, "\"fw\":\"0.1.7.1\"") &&
              strstr(s_resp, "\"manifest\":false"),
          "info on an empty card: %s", s_resp);

    char *tile = malloc(45000);
    memset(tile, 0x5A, 45000);
    code = call(HTTP_POST, "/dwm/file?path=previews%2FFlower%20of%20Life.thr.bin", tile, 45000);
    check(code == 200 && file_size("previews/flower of life.thr.bin") == 45000,
          "a tile is written, name decoded and lowercased (%d %s)", code, s_resp);
    check(file_size("previews/flower of life.thr.bin.tmp") == -1, "no temp file left behind");

    code = call(HTTP_POST, "/dwm/file?path=previews/flower+of+life.thr.bin", tile, 45000);
    check(code == 200 && file_size("previews/flower of life.thr.bin") == 45000, "rewriting a tile replaces it");

    code = call(HTTP_POST, "/dwm/file?path=previews/short.thr.bin", tile, 44999);
    check(code == 400 && file_size("previews/short.thr.bin") == -1, "a tile of the wrong size is refused (%d)", code);

    const char *bad_paths[] = {
        "/dwm/file?path=previews/../patterns.json",
        "/dwm/file?path=previews/..%2Fx.bin",
        "/dwm/file?path=previews/sub/x.bin",
        "/dwm/file?path=..%2F..%2Fetc.bin",
        "/dwm/file?path=/sdcard/previews/x.bin",
        "/dwm/file?path=previews/x.thr",
        "/dwm/file?path=previews/.hidden.bin",
        "/dwm/file?path=previews/a%3Ab.bin",
        "/dwm/file?path=previews/bad%2",
        "/dwm/file?path=settings.json",
        "/dwm/file",
    };
    for (size_t i = 0; i < sizeof(bad_paths) / sizeof(*bad_paths); i++) {
        code = call(HTTP_POST, bad_paths[i], tile, 45000);
        check(code == 400, "refused: %s (%d)", bad_paths[i], code);
    }

    const char *manifest = "[\"sacred/flower of life.thr\",\"spiral.thr\"]";
    code = call(HTTP_POST, "/dwm/file?path=patterns.json", manifest, strlen(manifest));
    check(code == 200 && file_size("patterns.json") == (long)strlen(manifest), "the manifest is written");
    const char *junk[] = {"{\"a\":1}", "[1,2]", "[\"ok\", nul", "not json"};
    for (size_t i = 0; i < sizeof(junk) / sizeof(*junk); i++) {
        code = call(HTTP_POST, "/dwm/file?path=patterns.json", junk[i], strlen(junk[i]));
        check(code == 400 && file_size("patterns.json") == (long)strlen(manifest),
              "a bad manifest is refused and the old one kept: %s", junk[i]);
    }

    code = call(HTTP_POST, "/dwm/file?path=previews/second.thr.bin", tile, 45000);
    code = call(HTTP_GET, "/dwm/list", NULL, 0);
    check(code == 200 && strstr(s_resp, "\"flower of life.thr.bin\"") && strstr(s_resp, "\"second.thr.bin\"") &&
              !strstr(s_resp, ".tmp"),
          "list: %s", s_resp);

    code = call(HTTP_DELETE, "/dwm/file?path=previews/second.thr.bin", NULL, 0);
    check(code == 200 && strstr(s_resp, "\"deleted\":true") && file_size("previews/second.thr.bin") == -1,
          "delete a tile");
    code = call(HTTP_DELETE, "/dwm/file?path=previews/second.thr.bin", NULL, 0);
    check(code == 200 && strstr(s_resp, "\"deleted\":false"), "deleting it again is fine");
    code = call(HTTP_DELETE, "/dwm/file?path=../x.bin", NULL, 0);
    check(code == 400, "delete outside the card is refused");

    code = call(HTTP_POST, "/dwm/reload", NULL, 0);
    check(code == 200 && s_reloads == 1 && s_cache_clears == 1, "reload clears the tile cache and reloads Browse");

    code = call(HTTP_GET, "/dwm/info", NULL, 0);
    check(code == 200 && strstr(s_resp, "\"manifest\":true") && strstr(s_resp, "card_free"), "info after: %s", s_resp);

    char big[300];
    memset(big, 'a', sizeof(big) - 1);
    big[sizeof(big) - 1] = '\0';
    char uri[400];
    snprintf(uri, sizeof(uri), "/dwm/file?path=previews/%s.bin", big);
    code = call(HTTP_POST, uri, tile, 45000);
    check(code == 400, "an over-long name is refused (%d)", code);

    // ---------------------------------------------------- dashboard (API 2)
    code = call(HTTP_GET, "/dwm/info", NULL, 0);
    check(code == 200 && strstr(s_resp, "\"dash_rev\":-1"),
          "info: no dashboard yet");

    const char *layout =
        "{\"v\":1,\"rev\":7,\"manager\":\"http://10.0.0.5:1111/\",\"cols\":4,\"rows\":3,\"tiles\":["
        "{\"id\":\"a\",\"x\":0,\"y\":0,\"w\":2,\"h\":1,\"style\":\"toggle\",\"title\":\"Lamp\",\"icon\":\"bulb\","
        "\"on\":true,\"level\":40,\"can_level\":true,\"sub\":\"40%\"},"
        "{\"id\":\"w\",\"x\":2,\"y\":0,\"w\":2,\"h\":1,\"style\":\"weather\",\"value\":\"7\u00b0\","
        "\"days\":[{\"d\":\"Today\",\"icon\":\"sun\",\"hi\":\"8\",\"lo\":3},{\"d\":\"Fri\",\"hi\":9.5,\"lo\":\"\"}]},"
        "{\"id\":\"e\",\"x\":0,\"y\":1,\"w\":1,\"h\":1,\"style\":\"event\",\"swatch\":\"#4caf50\",\"hot\":true,"
        "\"value\":\"Bins\"},"
        "{\"id\":\"n\",\"x\":1,\"y\":1,\"w\":1,\"h\":1}"
        "]}";
    s_home_changes = 0;
    code = call(HTTP_POST, "/dwm/dash", layout, strlen(layout));
    const dash_t *d = dash_model();
    check(code == 200 && s_home_changes == 1 && d->loaded && !d->restored && d->rev == 7 && d->count == 4,
          "a layout is taken and drawn (%d: %s)", code, s_resp);
    check(strcmp(d->manager, "http://10.0.0.5:1111") == 0, "manager address kept, trailing / dropped: %s",
          d->manager);
    check(file_size(DASH_FILE_REL) == (long)strlen(layout) && file_size(DASH_FILE_REL ".tmp") == -1,
          "the layout is kept on the card");
    const dash_tile_t *a = &d->tiles[0], *w = &d->tiles[1], *e = &d->tiles[2], *n = &d->tiles[3];
    check(a->style == DASH_STYLE_TOGGLE && a->on && a->level == 40 && a->can_level && a->w == 2 &&
              strcmp(a->title, "Lamp") == 0 && a->progress == -1,
          "toggle values parsed");
    check(w->style == DASH_STYLE_WEATHER && w->ndays == 2 && strcmp(w->days[0].lo, "3") == 0 &&
              strcmp(w->days[1].hi, "9.5") == 0 && w->days[1].lo[0] == '\0' && w->days[0].rain == -1 &&
              strcmp(w->value, "7\xC2\xB0") == 0,
          "weather days parsed, numbers or strings");
    check(e->has_swatch && e->swatch == 0x4caf50 && e->hot, "event swatch and hot parsed");
    check(n->style == DASH_STYLE_NONE && n->level == -1, "a tile without values yet");
    code = call(HTTP_GET, "/dwm/info", NULL, 0);
    check(strstr(s_resp, "\"dash_rev\":7") && strstr(s_resp, "\"dash_tiles\":4"), "info reports the dashboard");

    const char *values = "{\"rev\":7,\"tiles\":{\"a\":{\"style\":\"toggle\",\"title\":\"Lamp\",\"on\":false},"
                         "\"gone\":{\"style\":\"value\"}}}";
    s_home_changes = 0;
    code = call(HTTP_POST, "/dwm/dash/values", values, strlen(values));
    check(code == 200 && s_home_changes == 1 && !a->on && a->level == -1 && !a->can_level,
          "values replace a tile's values; an unknown tile is skipped (%d)", code);
    check(a->x == 0 && a->w == 2 && strcmp(a->id, "a") == 0, "geometry survives a values update");
    check(!a->can_color && a->hue == -1 && a->kelvin == -1 && a->kmin == 2000 && a->kmax == 6500,
          "no colour fields: a plain light");
    const char *colour = "{\"rev\":7,\"tiles\":{\"a\":{\"style\":\"toggle\",\"on\":true,\"can_color\":true,"
                         "\"can_temp\":true,\"kmin\":2200,\"kmax\":6500,\"hs\":[359.6,81.2],\"swatch\":\"#3034ff\"}}}";
    code = call(HTTP_POST, "/dwm/dash/values", colour, strlen(colour));
    check(code == 200 && a->can_color && a->can_temp && a->hue == 0 && a->sat == 81 && a->kmin == 2200 &&
              a->has_swatch && a->swatch == 0x3034ff && a->kelvin == -1,
          "a colour light: hs rounded (359.6 -> 0), its range and colour (hue %d sat %d)", a->hue, a->sat);
    const char *white = "{\"rev\":7,\"tiles\":{\"a\":{\"on\":false,\"can_temp\":true,\"kelvin\":2700,"
                        "\"kmin\":3000,\"kmax\":2000,\"hs\":[\"x\",1]}}}";
    code = call(HTTP_POST, "/dwm/dash/values", white, strlen(white));
    check(code == 200 && a->kelvin == 2700 && a->hue == -1 && a->kmin == 3000 && a->kmax == 6500,
          "a white light; a nonsense range and hs are ignored");
    const char *beat = "{\"rev\":7,\"tiles\":{}}";
    code = call(HTTP_POST, "/dwm/dash/values", beat, strlen(beat));
    check(code == 200, "an empty update (heartbeat) is fine");
    const char *old_rev = "{\"rev\":6,\"tiles\":{\"a\":{\"on\":true}}}";
    code = call(HTTP_POST, "/dwm/dash/values", old_rev, strlen(old_rev));
    check(code == 409 && !a->on, "values for another layout: 409, nothing changes");
    code = call(HTTP_POST, "/dwm/dash/values", "[1,2]", 5);
    check(code == 400, "nonsense values: 400");

    const char *bad[] = {
        "{\"rev\":8,\"cols\":4,\"rows\":3,\"tiles\":[{\"id\":\"a\",\"x\":3,\"y\":0,\"w\":2,\"h\":1}]}",
        "{\"rev\":8,\"cols\":4,\"rows\":3,\"tiles\":[{\"id\":\"a\",\"x\":0,\"y\":0,\"w\":2,\"h\":2},"
        "{\"id\":\"b\",\"x\":1,\"y\":1,\"w\":1,\"h\":1}]}",
        "{\"rev\":8,\"cols\":4,\"rows\":3,\"tiles\":[{\"id\":\"a\",\"x\":0,\"y\":0,\"w\":1,\"h\":1},"
        "{\"id\":\"a\",\"x\":1,\"y\":0,\"w\":1,\"h\":1}]}",
        "{\"rev\":8,\"cols\":9,\"rows\":3,\"tiles\":[]}",
        "{\"rev\":8,\"manager\":\"ftp://x\",\"cols\":4,\"rows\":3,\"tiles\":[]}",
        "{\"cols\":4,\"rows\":3,\"tiles\":[]}",
        "{\"rev\":8,\"cols\":4,\"rows\":3,\"tiles\":{}}",
        "not json",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        s_home_changes = 0;
        code = call(HTTP_POST, "/dwm/dash", bad[i], strlen(bad[i]));
        check(code == 400 && s_home_changes == 0 && d->rev == 7 && d->count == 4 &&
                  file_size(DASH_FILE_REL) == (long)strlen(layout),
              "bad layout %d refused, the old one stays (%d: %s)", (int)i, code, s_resp);
    }

    // Long text is cut on a character boundary, never inside a UTF-8 sequence
    char longval[256];
    strcpy(longval, "{\"rev\":7,\"tiles\":{\"a\":{\"title\":\"");
    for (int i = 0; i < 60; i++) {
        strcat(longval, "\xC3\xA9");  // é, 2 bytes
    }
    strcat(longval, "\"}}}");
    code = call(HTTP_POST, "/dwm/dash/values", longval, strlen(longval));
    size_t tl = strlen(a->title);
    check(code == 200 && tl == sizeof(a->title) - 1 - 1 && tl % 2 == 0,
          "a long title is cut on a character boundary (%u bytes)", (unsigned)tl);

    // Restart: the card's copy draws at once, but is stale until resent
    check(dash_restore(SDCARD_MOUNT "/" DASH_FILE_REL) && d->restored && d->rev == 7 && d->count == 4 &&
              d->tiles[0].on,
          "the saved layout comes back after a restart, marked stale");
    code = call(HTTP_POST, "/dwm/dash/values", beat, strlen(beat));
    check(code == 409, "a restored layout asks for everything (409)");
    code = call(HTTP_GET, "/dwm/info", NULL, 0);
    check(strstr(s_resp, "\"dash_rev\":-1") != NULL, "and says so in info");
    code = call(HTTP_POST, "/dwm/dash", layout, strlen(layout));
    check(code == 200 && !d->restored, "a fresh layout makes it live again");

    const char *empty = "{\"rev\":9,\"cols\":4,\"rows\":3,\"tiles\":[]}";
    code = call(HTTP_POST, "/dwm/dash", empty, strlen(empty));
    check(code == 200 && d->loaded && d->count == 0, "an empty dashboard is a dashboard (Home hides)");

    // ---------------------------------------------------- upside down (API 3)
    code = call(HTTP_GET, "/dwm/info", NULL, 0);
    check(strstr(s_resp, "\"flip\":false") != NULL, "info: the right way up");
    code = call(HTTP_POST, "/dwm/screen", "{\"flip\":true}", 13);
    check(code == 200 && s_flip && s_settings.flip_180 && s_flip_saved && strstr(s_resp, "\"flip\":true"),
          "flip: applied, kept in settings and saved (%d: %s)", code, s_resp);
    code = call(HTTP_GET, "/dwm/info", NULL, 0);
    check(strstr(s_resp, "\"flip\":true") != NULL, "info says it is upside down");
    code = call(HTTP_POST, "/dwm/screen", "{\"flip\":1}", 10);
    check(code == 400 && s_flip, "flip must be true or false (%d)", code);
    code = call(HTTP_POST, "/dwm/screen", "{\"home_after\":300}", 18);
    check(code == 200 && s_settings.home_after_s == 300 && s_home_chip_syncs == 1 && s_flip &&
              strstr(s_resp, "\"home_after\":300"),
          "home_after alone: kept, Control's chips told, flip untouched (%s)", s_resp);
    code = call(HTTP_POST, "/dwm/screen", "{\"home_after\":-5}", 18);
    check(code == 400 && s_settings.home_after_s == 300, "a negative home_after is refused");
    code = call(HTTP_POST, "/dwm/screen", "{}", 2);
    check(code == 400, "nothing to set: 400");
    code = call(HTTP_POST, "/dwm/screen", "{\"flip\":false}", 14);
    check(code == 200 && !s_flip && !s_flip_saved, "and back");

    // ---------------------------------------------------- alerts (API 4)
    code = call(HTTP_GET, "/dwm/info", NULL, 0);
    check(strstr(s_resp, "\"api\":4") && strstr(s_resp, "\"alert\":null") && strstr(s_resp, "\"home_after\":300"),
          "info: API 4, no alert, home_after");
    const char *al = "{\"id\":\"door\",\"title\":\"Front door\",\"message\":\"Someone is at the door\","
                     "\"icon\":\"person\",\"level\":\"critical\",\"buttons\":[\"Unlock\",\"\",\"Ignore\",\"Call\",\"Too many\"],"
                     "\"more\":2,\"manager\":\"http://10.0.0.5:1111/\"}";
    code = call(HTTP_POST, "/dwm/alert", al, strlen(al));
    check(code == 200 && s_alert_shows == 1 && strcmp(s_shown.id, "door") == 0 && s_shown.level == ALERT_CRITICAL &&
              s_shown.nbuttons == 3 && strcmp(s_shown.buttons[1], "Ignore") == 0 && s_shown.more == 2 &&
              strcmp(s_shown.manager, "http://10.0.0.5:1111") == 0 && strcmp(s_shown.icon, "person") == 0,
          "an alert is shown: empty buttons skipped, three at most (%d: %s)", code, s_resp);
    code = call(HTTP_GET, "/dwm/info", NULL, 0);
    check(strstr(s_resp, "\"alert\":\"door\"") != NULL, "info names the alert showing");
    const char *bad_alerts[] = {"{\"title\":\"no id\"}", "{\"id\":\"x\"}",
                                "{\"id\":\"0123456789012345678901234\",\"title\":\"t\"}", "[]"};
    for (size_t i = 0; i < sizeof(bad_alerts) / sizeof(bad_alerts[0]); i++) {
        code = call(HTTP_POST, "/dwm/alert", bad_alerts[i], strlen(bad_alerts[i]));
        check(code == 400 && s_alert_shows == 1, "bad alert %d refused (%d: %s)", (int)i, code, s_resp);
    }
    const char *plain_alert = "{\"id\":\"bins\",\"message\":\"Bins out tonight\",\"level\":\"nonsense\"}";
    code = call(HTTP_POST, "/dwm/alert", plain_alert, strlen(plain_alert));
    check(code == 200 && s_shown.level == ALERT_INFO && s_shown.nbuttons == 0 && s_shown.manager[0] == '\0' &&
              s_shown.title[0] == '\0',
          "a message alone is an info alert");
    code = call(HTTP_POST, "/dwm/alert", "{\"clear\":true}", 14);
    check(code == 200 && s_alert_clears == 1 && strstr(s_resp, "\"showing\":null"), "clear takes it down");

    free(tile);
    printf("%s\n", s_fail ? "FAILED" : "all ok");
    return s_fail ? 1 : 0;
}
