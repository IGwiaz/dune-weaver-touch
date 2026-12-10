// Home dashboard model (fork addition). See dash.h.
#include "app/dash.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"

// ~8 KB: in PSRAM, not .bss. Internal RAM is what the WiFi driver starves
// on (CLAUDE.md), and nothing here is touched from an ISR or by DMA.
static dash_t *s_model;
static uint32_t s_dirty;
static bool s_dirty_all;

static dash_t *alloc_model(void)
{
    dash_t *d = heap_caps_malloc(sizeof(dash_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (d == NULL) {
        d = malloc(sizeof(dash_t));
    }
    if (d != NULL) {
        memset(d, 0, sizeof(*d));
    }
    return d;
}

dash_t *dash_model(void)
{
    if (s_model == NULL) {
        s_model = alloc_model();
        if (s_model == NULL) {
            abort();  // 8 KB at boot with 8 MB of PSRAM: nothing else would run either
        }
    }
    return s_model;
}
#define s_dash (*dash_model())

// ------------------------------------------------------------------ helpers

void dash_copy_str(char *dst, size_t cap, const cJSON *item)
{
    dst[0] = '\0';
    if (cJSON_IsString(item) && item->valuestring != NULL) {
        // Cut on a character boundary: a UTF-8 sequence split in two would
        // draw as garbage.
        size_t n = strlen(item->valuestring);
        if (n >= cap) {
            n = cap - 1;
            while (n > 0 && ((unsigned char)item->valuestring[n] & 0xC0) == 0x80) {
                n--;
            }
        }
        memcpy(dst, item->valuestring, n);
        dst[n] = '\0';
    } else if (cJSON_IsNumber(item)) {
        // A number where text is expected (a forecast's hi/lo): print it the
        // way the Manager would. %g bounds the length, so the copy can only
        // shorten it, which -Wformat-truncation can see.
        double v = item->valuedouble;
        char num[32];
        if (v > -1e15 && v < 1e15 && v == (double)(long long)v) {
            snprintf(num, sizeof(num), "%lld", (long long)v);
        } else {
            snprintf(num, sizeof(num), "%.4g", v);
        }
        size_t n = strlen(num);
        n = n < cap ? n : cap - 1;
        memcpy(dst, num, n);
        dst[n] = '\0';
    }
}

static bool get_bool(const cJSON *o, const char *key)
{
    return cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(o, key));
}

// Number 0..100, or -1 for null/absent/nonsense.
static int get_pct(const cJSON *o, const char *key)
{
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(o, key);
    if (!cJSON_IsNumber(it)) {
        return -1;
    }
    double v = it->valuedouble;
    if (v != v) {  // NaN
        return -1;
    }
    return v < 0 ? 0 : v > 100 ? 100 : (int)(v + 0.5);
}

static bool get_int(const cJSON *o, const char *key, int *out)
{
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(o, key);
    if (!cJSON_IsNumber(it)) {
        return false;
    }
    *out = it->valueint;
    return true;
}

static dash_style_t parse_style(const cJSON *item)
{
    static const struct {
        const char *name;
        dash_style_t style;
    } STYLES[] = {
        {"toggle", DASH_STYLE_TOGGLE}, {"button", DASH_STYLE_BUTTON}, {"value", DASH_STYLE_VALUE},
        {"weather", DASH_STYLE_WEATHER}, {"event", DASH_STYLE_EVENT}, {"clock", DASH_STYLE_CLOCK},
        {"table", DASH_STYLE_TABLE},
    };
    if (!cJSON_IsString(item)) {
        return DASH_STYLE_NONE;
    }
    for (size_t i = 0; i < sizeof(STYLES) / sizeof(STYLES[0]); i++) {
        if (strcmp(item->valuestring, STYLES[i].name) == 0) {
            return STYLES[i].style;
        }
    }
    // A style this firmware does not know yet: still show the words
    return DASH_STYLE_VALUE;
}

static bool parse_colour(const cJSON *item, uint32_t *out)
{
    if (!cJSON_IsString(item)) {
        return false;
    }
    const char *s = item->valuestring;
    if (s[0] != '#' || strlen(s) != 7) {
        return false;
    }
    char *end = NULL;
    unsigned long v = strtoul(s + 1, &end, 16);
    if (end == NULL || *end != '\0') {
        return false;
    }
    *out = (uint32_t)v;
    return true;
}

// Replace a tile's values with those in `o` (geometry and id are kept).
static void set_values(dash_tile_t *t, const cJSON *o)
{
    t->style = parse_style(cJSON_GetObjectItemCaseSensitive(o, "style"));
    dash_copy_str(t->title, sizeof(t->title), cJSON_GetObjectItemCaseSensitive(o, "title"));
    dash_copy_str(t->icon, sizeof(t->icon), cJSON_GetObjectItemCaseSensitive(o, "icon"));
    dash_copy_str(t->sub, sizeof(t->sub), cJSON_GetObjectItemCaseSensitive(o, "sub"));
    dash_copy_str(t->value, sizeof(t->value), cJSON_GetObjectItemCaseSensitive(o, "value"));
    dash_copy_str(t->unit, sizeof(t->unit), cJSON_GetObjectItemCaseSensitive(o, "unit"));
    t->has_swatch = parse_colour(cJSON_GetObjectItemCaseSensitive(o, "swatch"), &t->swatch);
    t->on = get_bool(o, "on");
    t->na = get_bool(o, "na");
    t->hot = get_bool(o, "hot");
    t->can_level = get_bool(o, "can_level");
    t->level = get_pct(o, "level");
    t->progress = get_pct(o, "progress");
    t->can_color = get_bool(o, "can_color");
    t->can_temp = get_bool(o, "can_temp");
    t->hue = -1;
    t->sat = -1;
    const cJSON *hs = cJSON_GetObjectItemCaseSensitive(o, "hs");
    if (cJSON_GetArraySize(hs) == 2 && cJSON_IsNumber(cJSON_GetArrayItem(hs, 0)) &&
        cJSON_IsNumber(cJSON_GetArrayItem(hs, 1))) {
        double h = cJSON_GetArrayItem(hs, 0)->valuedouble, sv = cJSON_GetArrayItem(hs, 1)->valuedouble;
        if (h == h && sv == sv && h > -1e6 && h < 1e6) {  // not NaN, and fmod-free range
            int hi = (int)(h + 0.5) % 360;
            t->hue = (int16_t)(hi < 0 ? hi + 360 : hi);
            t->sat = (int8_t)(sv < 0 ? 0 : sv > 100 ? 100 : (int)(sv + 0.5));
        }
    }
    int k = -1;
    t->kelvin = get_int(o, "kelvin", &k) && k > 0 ? k : -1;
    t->kmin = get_int(o, "kmin", &k) && k > 0 ? k : 2000;
    t->kmax = get_int(o, "kmax", &k) && k > t->kmin ? k : 6500;
    t->ndays = 0;
    const cJSON *days = cJSON_GetObjectItemCaseSensitive(o, "days");
    const cJSON *d;
    cJSON_ArrayForEach(d, days)
    {
        if (t->ndays >= DASH_MAX_DAYS) {
            break;
        }
        if (!cJSON_IsObject(d)) {
            continue;
        }
        dash_day_t *day = &t->days[t->ndays++];
        dash_copy_str(day->d, sizeof(day->d), cJSON_GetObjectItemCaseSensitive(d, "d"));
        dash_copy_str(day->icon, sizeof(day->icon), cJSON_GetObjectItemCaseSensitive(d, "icon"));
        dash_copy_str(day->hi, sizeof(day->hi), cJSON_GetObjectItemCaseSensitive(d, "hi"));
        dash_copy_str(day->lo, sizeof(day->lo), cJSON_GetObjectItemCaseSensitive(d, "lo"));
        day->rain = get_pct(d, "rain");
    }
}

// ------------------------------------------------------------------ public

int dash_apply_layout(const cJSON *root, char *err, size_t err_len)
{
#define BAD(...)                                \
    do {                                        \
        snprintf(err, err_len, __VA_ARGS__);    \
        free(next);                             \
        return -1;                              \
    } while (0)

    dash_t *next = alloc_model();
    if (next == NULL) {
        snprintf(err, err_len, "out of memory");
        return -1;
    }
    if (!cJSON_IsObject(root)) {
        BAD("not a JSON object");
    }
    int rev = 0, cols = 0, rows = 0;
    if (!get_int(root, "rev", &rev)) {
        BAD("rev missing");
    }
    if (!get_int(root, "cols", &cols) || !get_int(root, "rows", &rows) || cols < 1 ||
        rows < 1 || cols > DASH_MAX_GRID || rows > DASH_MAX_GRID) {
        BAD("cols and rows must be 1..%d", DASH_MAX_GRID);
    }
    const cJSON *manager = cJSON_GetObjectItemCaseSensitive(root, "manager");
    if (cJSON_IsString(manager) && manager->valuestring[0] != '\0') {
        const char *m = manager->valuestring;
        if (strncmp(m, "http://", 7) != 0 && strncmp(m, "https://", 8) != 0) {
            BAD("manager must be an http:// address");
        }
        if (strlen(m) >= sizeof(next->manager)) {
            BAD("manager address too long");
        }
        strcpy(next->manager, m);
        size_t n = strlen(next->manager);
        while (n > 0 && next->manager[n - 1] == '/') {
            next->manager[--n] = '\0';
        }
    }
    const cJSON *tiles = cJSON_GetObjectItemCaseSensitive(root, "tiles");
    if (!cJSON_IsArray(tiles)) {
        BAD("tiles must be a list");
    }
    if (cJSON_GetArraySize(tiles) > DASH_MAX_TILES) {
        BAD("at most %d tiles", DASH_MAX_TILES);
    }
    uint64_t used = 0;  // one bit per cell of the (at most 8x8) grid
    const cJSON *it;
    cJSON_ArrayForEach(it, tiles)
    {
        dash_tile_t *t = &next->tiles[next->count];
        const cJSON *id = cJSON_GetObjectItemCaseSensitive(it, "id");
        if (!cJSON_IsString(id) || id->valuestring[0] == '\0' ||
            strlen(id->valuestring) >= sizeof(t->id)) {
            BAD("tile %d: id missing or too long", next->count);
        }
        int x = -1, y = -1, w = 0, h = 0;
        get_int(it, "x", &x);
        get_int(it, "y", &y);
        get_int(it, "w", &w);
        get_int(it, "h", &h);
        if (x < 0 || y < 0 || w < 1 || h < 1 || x + w > cols || y + h > rows) {
            BAD("tile %s is outside the grid", id->valuestring);
        }
        for (int j = y; j < y + h; j++) {
            for (int i = x; i < x + w; i++) {
                uint64_t bit = 1ULL << (j * DASH_MAX_GRID + i);
                if (used & bit) {
                    BAD("tile %s overlaps another", id->valuestring);
                }
                used |= bit;
            }
        }
        for (int k = 0; k < next->count; k++) {
            if (strcmp(next->tiles[k].id, id->valuestring) == 0) {
                BAD("tile id %s is used twice", id->valuestring);
            }
        }
        strcpy(t->id, id->valuestring);
        t->x = (uint8_t)x;
        t->y = (uint8_t)y;
        t->w = (uint8_t)w;
        t->h = (uint8_t)h;
        set_values(t, it);
        next->count++;
    }
#undef BAD
    next->loaded = true;
    next->restored = false;
    next->rev = rev;
    next->cols = (uint8_t)cols;
    next->rows = (uint8_t)rows;
    s_dash = *next;
    free(next);
    s_dirty_all = true;
    s_dirty = 0;
    return 0;
}

int dash_apply_values(const cJSON *root)
{
    int rev = 0;
    if (!cJSON_IsObject(root) || !get_int(root, "rev", &rev)) {
        return 400;
    }
    const cJSON *tiles = cJSON_GetObjectItemCaseSensitive(root, "tiles");
    if (!cJSON_IsObject(tiles)) {
        return 400;
    }
    if (!s_dash.loaded || s_dash.restored || rev != s_dash.rev) {
        return 409;
    }
    const cJSON *it;
    cJSON_ArrayForEach(it, tiles)
    {
        int i = dash_find(it->string);
        if (i < 0 || !cJSON_IsObject(it)) {
            continue;  // a tile from a newer layout: the next full push brings it
        }
        set_values(&s_dash.tiles[i], it);
        s_dirty |= 1u << i;
    }
    return 200;
}

uint32_t dash_take_dirty(bool *all)
{
    uint32_t d = s_dirty;
    *all = s_dirty_all;
    s_dirty = 0;
    s_dirty_all = false;
    return d;
}

int dash_find(const char *id)
{
    if (id == NULL) {
        return -1;
    }
    for (int i = 0; i < s_dash.count; i++) {
        if (strcmp(s_dash.tiles[i].id, id) == 0) {
            return i;
        }
    }
    return -1;
}

bool dash_restore(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        return false;
    }
    char *buf = NULL;
    bool ok = false;
    if (fseek(f, 0, SEEK_END) == 0) {
        long n = ftell(f);
        if (n > 0 && n < 256 * 1024 && fseek(f, 0, SEEK_SET) == 0 &&
            (buf = malloc((size_t)n + 1)) != NULL && fread(buf, 1, (size_t)n, f) == (size_t)n) {
            buf[n] = '\0';
            cJSON *root = cJSON_ParseWithLength(buf, (size_t)n);
            char err[80];
            ok = root != NULL && dash_apply_layout(root, err, sizeof(err)) == 0;
            cJSON_Delete(root);
        }
    }
    free(buf);
    fclose(f);
    if (ok) {
        s_dash.restored = true;
    }
    return ok;
}
