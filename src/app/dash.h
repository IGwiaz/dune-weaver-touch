// Home dashboard model (fork addition, Dune Weaver Manager).
//
// The Manager owns the dashboard: it decides the tiles, talks to Home
// Assistant and works out every number. The panel keeps the last layout it was
// sent, draws it (page_home.c) and posts taps back. This is that layout as
// plain data, parsed from the Manager's JSON:
//
//   layout  {"v":1,"rev":N,"manager":"http://host:1111","cols":4,"rows":3,
//            "tiles":[{"id","x","y","w","h", ...values}]}
//   values  {"rev":N,"tiles":{"<id>":{...values}}}   each entry is the tile's
//            WHOLE value set, so it replaces what the tile had
//
// Values: style, title, icon, sub, value, unit, swatch, on, na, hot, can_level,
// level, progress, days[{d,icon,hi,lo,rain}], and for lights can_color,
// can_temp, kmin, kmax, hs [h, s], kelvin (swatch is then the light's colour).
// Unknown keys are ignored, so the Manager can grow new ones without breaking
// older panels.
//
// No locking here: the model is only touched with the LVGL lock held (the
// /dwm/ handlers take it), which is also what page_home draws under.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cJSON.h"

#define DASH_MAX_TILES 16
#define DASH_MAX_DAYS 6
#define DASH_MAX_GRID 8         // cols and rows
#define DASH_URL_MAX 128
#define DASH_FILE_REL "dash.json"  // the last layout, on the card, so a restart draws at once

typedef enum {
    DASH_STYLE_NONE = 0,  // a tile the Manager has no values for yet
    DASH_STYLE_TOGGLE,
    DASH_STYLE_BUTTON,
    DASH_STYLE_VALUE,
    DASH_STYLE_WEATHER,
    DASH_STYLE_EVENT,
    DASH_STYLE_CLOCK,
    DASH_STYLE_TABLE,
} dash_style_t;

typedef struct {
    char d[12];       // "Today", "Mon"
    char icon[12];
    char hi[8];
    char lo[8];
    int rain;         // %, -1 unknown
} dash_day_t;

typedef struct {
    char id[24];
    uint8_t x, y, w, h;

    dash_style_t style;
    char title[48];
    char icon[12];
    char sub[64];
    char value[48];
    char unit[12];
    bool has_swatch;
    uint32_t swatch;  // 0xRRGGBB, the calendar's own colour
    bool on, na, hot, can_level;
    int level;        // 0..100, -1 none
    int progress;     // 0..100, -1 none
    bool can_color;   // a light that takes any colour (hue/saturation)
    bool can_temp;    // a light with a white temperature
    int16_t hue;      // 0..359, -1 unknown (a colour light that is on)
    int8_t sat;       // 0..100, -1 unknown
    int kelvin;       // -1 unless it is showing a white
    int kmin, kmax;   // its white range
    uint8_t ndays;
    dash_day_t days[DASH_MAX_DAYS];
} dash_tile_t;

typedef struct {
    bool loaded;      // a layout is held (may have no tiles: the Manager cleared it)
    bool restored;    // read back from the card at boot: values may be stale, so
                      // value updates are refused until the Manager resends it all
    int rev;
    char manager[DASH_URL_MAX];
    uint8_t cols, rows;
    uint8_t count;
    dash_tile_t tiles[DASH_MAX_TILES];
} dash_t;

// The one model. Never NULL.
dash_t *dash_model(void);

// Replace the layout. Returns 0, or -1 with `err` set (the model is untouched).
int dash_apply_layout(const cJSON *root, char *err, size_t err_len);

// Merge a values update. Returns 200 when applied, 409 when it is for another
// layout (rev mismatch, nothing loaded, or a restored layout: the Manager then
// sends everything), 400 when malformed. Changed tiles are marked dirty.
int dash_apply_values(const cJSON *root);

// Tiles that changed since the last call (bit i = tiles[i]); `all` is set
// when the whole layout was replaced. Clears both.
uint32_t dash_take_dirty(bool *all);

// Boot: read the layout saved by the last /dwm/dash. Marks it `restored`.
bool dash_restore(const char *path);

// "abc" for a tile id, or -1.
int dash_find(const char *id);

// Copy a JSON string (or a number, printed) into dst, cut on a UTF-8
// character boundary to fit cap. "" for anything else.
void dash_copy_str(char *dst, size_t cap, const cJSON *item);
