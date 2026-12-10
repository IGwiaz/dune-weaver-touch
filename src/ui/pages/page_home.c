// Home: the Dune Weaver Manager's dashboard (fork addition).
//
// The Manager decides the tiles and works out every value (it is the one
// talking to Home Assistant); this page draws what it was last sent and posts
// taps back to {manager}/api/dash/tap. The model is app/dash.c, fed by the
// /dwm/dash routes in net/dwm_api.c, which call page_home_changed() with the
// LVGL lock held. The tab only appears once a layout with tiles has arrived.
//
// Tiles mirror the Manager's own preview (app/static/dashboard.js tileBody):
// same styles, same grid, same icon keys, so what you build there is what you
// get here. Its canvas is exactly this page on the 800x480 panels.
//
// Freshness: a layout read back from the card at boot, or one the Manager has
// gone quiet on (it sends an empty update at least once a minute), is drawn
// dimmed and the panel asks the Manager to resend everything (/api/dash/hello)
// with a growing pause until it does.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_log.h"
#include "esp_lvgl_port.h"

#include "../../app/dash.h"
#include "../../app/jobs.h"
#include "../../net/dwm_client.h"
#include "../theme.h"
#include "../ui.h"
#include "pages.h"

static const char *TAG = "page_home";

#if defined(BOARD_PANEL_800X480)
LV_FONT_DECLARE(dash_icons_28)
LV_FONT_DECLARE(dash_weather_48)
LV_FONT_DECLARE(dash_num_48)
LV_FONT_DECLARE(dash_val_30)
#define F_ICON (&dash_icons_28)
#define F_WICON (&dash_weather_48)
#define F_CLOCK (&dash_num_48)
#define F_VALUE (&dash_val_30)
#else
LV_FONT_DECLARE(dash_icons_36)
LV_FONT_DECLARE(dash_weather_62)
LV_FONT_DECLARE(dash_num_62)
LV_FONT_DECLARE(dash_val_40)
#define F_ICON (&dash_icons_36)
#define F_WICON (&dash_weather_62)
#define F_CLOCK (&dash_num_62)
#define F_VALUE (&dash_val_40)
#endif

#define GAP TH_SPACE_MD
#define BAR_H TH_S(4)
#define TAP_TIMEOUT_MS 3000
#define FLIP_HOLD_MS 3000        // an optimistic toggle waits this long for the Manager to agree
#define QUIET_MS (3 * 60 * 1000) // no word from the Manager for this long = stale
#define HELLO_FIRST_MS 3000
#define HELLO_MAX_MS (5 * 60 * 1000)

// The Manager's icon keys (app/dashboard.py) -> Material Icons Round. Keep in
// step with ICONS in tools/gen_dash_fonts.sh: a glyph missing from the font
// draws as nothing.
static const struct {
    const char *key;
    const char *utf8;
} DASH_ICONS[] = {
    {"bulb", "\xEE\x83\xB0"},     // U+E0F0 lightbulb
    {"power", "\xEE\xA2\xAC"},    // U+E8AC
    {"fan", "\xEE\x8C\xB2"},      // U+E332 toys
    {"blind", "\xEE\x8A\x86"},    // U+E286 blinds
    {"auto", "\xEE\xB0\xA0"},     // U+EC20
    {"media", "\xEE\x8C\xAD"},    // U+E32D speaker
    {"thermo", "\xEF\x81\xB6"},   // U+F076 thermostat
    {"scene", "\xEE\x99\x9F"},    // U+E65F
    {"play", "\xEE\x80\xB7"},     // U+E037
    {"pause", "\xEE\x80\xB4"},    // U+E034
    {"press", "\xEE\xA0\xB7"},    // U+E837
    {"calendar", "\xEE\xA4\xB5"}, // U+E935
    {"bin", "\xEE\xA1\xB2"},      // U+E872 delete
    {"sun", "\xEE\x90\xB0"},      // U+E430
    {"moon", "\xEE\xBD\x84"},     // U+EF44
    {"cloud", "\xEE\x90\xAD"},    // U+E42D
    {"partly", "\xEE\x8F\x9D"},   // U+E3DD filter_drama
    {"rain", "\xEF\x86\xAD"},     // U+F1AD umbrella
    {"snow", "\xEE\xAC\xBB"},     // U+EB3B
    {"storm", "\xEE\xAF\x9B"},    // U+EBDB
    {"fog", "\xEE\x8F\x87"},      // U+E3C7
    {"wind", "\xEE\xBF\x98"},     // U+EFD8
    {"alert", "\xEE\x80\x82"},    // U+E002
    {"gauge", "\xEE\xA7\xA4"},    // U+E9E4
    {"drop", "\xEE\x9E\x98"},     // U+E798
    {"bolt", "\xEE\xA8\x8B"},     // U+EA0B
    {"battery", "\xEE\x86\xA4"},  // U+E1A4
    {"leaf", "\xEE\xA8\xB5"},     // U+EA35
    {"dot", "\xEE\xBD\x8A"},      // U+EF4A
    {"person", "\xEE\x9F\xBD"},   // U+E7FD
    {"clock", "\xEE\xA2\xB5"},    // U+E8B5
    {"table", "\xEE\x80\x99"},    // U+E019 album
};

// Page state: LVGL task / lvgl_port_lock only.
static lv_obj_t *s_page;
static lv_obj_t *s_empty;
static lv_obj_t *s_tiles[DASH_MAX_TILES];
static uint32_t s_flip_mask;               // tiles drawn flipped until the Manager answers
static uint32_t s_flip_at[DASH_MAX_TILES];
static uint32_t s_last_contact;            // lv_tick of the last /dwm/dash*, 0 = never
static uint32_t s_next_hello;              // lv_tick
static uint32_t s_hello_wait = HELLO_FIRST_MS;
static bool s_hello_busy;
static lv_obj_t *s_level_scrim;
static char s_level_tile[sizeof(((dash_tile_t *)0)->id)];
static lv_obj_t *s_level_pct;

static const char *icon_for(const char *key)
{
    for (size_t i = 0; i < sizeof(DASH_ICONS) / sizeof(DASH_ICONS[0]); i++) {
        if (strcmp(DASH_ICONS[i].key, key) == 0) {
            return DASH_ICONS[i].utf8;
        }
    }
    return "\xEE\xBD\x8A";  // dot: an icon key newer than this firmware
}

// Decorative box: never scrolls and never takes a touch meant for the tile
// underneath (CLAUDE.md: a bare lv_obj is clickable and swallows the tap).
static lv_obj_t *box(lv_obj_t *parent)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICKABLE);
    return o;
}

static lv_obj_t *row(lv_obj_t *parent, int gap)
{
    lv_obj_t *r = box(parent);
    lv_obj_set_size(r, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(r, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(r, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(r, gap, 0);
    return r;
}

static lv_obj_t *text(lv_obj_t *parent, const lv_font_t *font, lv_color_t color, const char *s)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_label_set_text(l, s);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, color, 0);
    return l;
}

// One line, cut with "..." at the width it is given.
static lv_obj_t *line(lv_obj_t *parent, const lv_font_t *font, lv_color_t color, const char *s)
{
    lv_obj_t *l = text(parent, font, color, s);
    lv_obj_set_width(l, LV_PCT(100));
    lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_DOTS);
    return l;
}

static void spacer(lv_obj_t *parent)
{
    lv_obj_t *s = box(parent);
    lv_obj_set_width(s, 1);
    lv_obj_set_flex_grow(s, 1);
}

static void bar(lv_obj_t *parent, int pct, lv_color_t fill)
{
    lv_obj_t *b = box(parent);
    lv_obj_set_size(b, LV_PCT(100), BAR_H);
    lv_obj_set_style_radius(b, BAR_H / 2, 0);
    lv_obj_set_style_bg_color(b, th.border, 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    if (pct > 0) {
        lv_obj_t *i = box(b);
        lv_obj_set_size(i, LV_PCT(pct), BAR_H);
        lv_obj_set_style_radius(i, BAR_H / 2, 0);
        lv_obj_set_style_bg_color(i, fill, 0);
        lv_obj_set_style_bg_opa(i, LV_OPA_COVER, 0);
    }
}

// Icon + title, the top line of most tiles.
static void head(lv_obj_t *tile, const char *icon, lv_color_t icon_color, const char *title,
                 lv_color_t title_color)
{
    lv_obj_t *r = row(tile, TH_SPACE_SM);
    text(r, F_ICON, icon_color, icon_for(icon));
    if (title != NULL && title[0] != '\0') {
        lv_obj_t *t = text(r, TH_FONT_TITLE, title_color, title);
        lv_obj_set_width(t, 1);
        lv_obj_set_flex_grow(t, 1);
        lv_label_set_long_mode(t, LV_LABEL_LONG_MODE_DOTS);
    }
}

// ------------------------------------------------------------------ styles

typedef struct {
    lv_color_t text, text2, icon, accent;
} ink_t;

static void draw_toggle(lv_obj_t *tile, const dash_tile_t *t, bool on, const ink_t *k)
{
    head(tile, t->icon, on ? k->accent : k->icon, NULL, k->text);
    spacer(tile);
    line(tile, TH_FONT_TITLE, k->text, t->title);
    line(tile, TH_FONT_BODY, k->text2, t->sub);
    if (t->style == DASH_STYLE_TOGGLE && on && t->level >= 0) {
        bar(tile, t->level, k->accent);
    }
}

static void draw_value(lv_obj_t *tile, const dash_tile_t *t, const ink_t *k)
{
    head(tile, t->icon, k->icon, t->title, k->text);
    spacer(tile);
    lv_obj_t *r = row(tile, TH_SPACE_XS);
    lv_obj_set_flex_align(r, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_END);
    lv_obj_t *v = text(r, F_VALUE, k->text, t->value);
    lv_label_set_long_mode(v, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_max_width(v, LV_PCT(100), 0);
    if (t->unit[0] != '\0') {
        lv_obj_t *u = text(r, TH_FONT_BODY, k->text2, t->unit);
        // sit the unit on the number's baseline, not the line box's bottom
        lv_obj_set_style_pad_bottom(u, F_VALUE->base_line - TH_FONT_BODY->base_line, 0);
    }
    if (t->sub[0] != '\0') {
        line(tile, TH_FONT_CAPTION, k->text2, t->sub);
    }
}

static void draw_event(lv_obj_t *tile, const dash_tile_t *t, const ink_t *k)
{
    head(tile, t->icon, t->hot ? k->accent : k->icon, t->title, k->text);
    spacer(tile);
    lv_obj_t *r = row(tile, TH_SPACE_SM);
    lv_obj_set_flex_align(r, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    if (t->has_swatch) {
        // The calendar's own colour: data, not theme, so it is the one literal here
        // (centred on the first line of text, which a wrapper of one line's height does)
        int d = TH_S(10);
        lv_obj_t *cell = box(r);
        lv_obj_set_size(cell, TH_SQUARE_W(d), lv_font_get_line_height(TH_FONT_TITLE));
        lv_obj_t *sw = box(cell);
        lv_obj_set_size(sw, TH_SQUARE_W(d), d);
        lv_obj_center(sw);
        lv_obj_set_style_radius(sw, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(sw, lv_color_hex(t->swatch), 0);
        lv_obj_set_style_bg_opa(sw, LV_OPA_COVER, 0);
    }
    lv_obj_t *v = text(r, TH_FONT_TITLE, k->text, t->value);
    lv_obj_set_width(v, 1);
    lv_obj_set_flex_grow(v, 1);
    lv_label_set_long_mode(v, LV_LABEL_LONG_MODE_DOTS);
    // two lines at most, then "..."
    lv_obj_set_style_max_height(v, 2 * lv_font_get_line_height(TH_FONT_TITLE), 0);
    if (t->sub[0] != '\0') {
        line(tile, TH_FONT_BODY, t->hot ? k->accent : k->text2, t->sub);
    }
}

static void draw_clock(lv_obj_t *tile, const dash_tile_t *t, const ink_t *k)
{
    lv_obj_set_flex_align(tile, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    text(tile, F_CLOCK, k->text, t->value);
    if (t->sub[0] != '\0') {
        lv_obj_t *s = line(tile, TH_FONT_BODY, k->text2, t->sub);
        lv_obj_set_style_text_align(s, LV_TEXT_ALIGN_CENTER, 0);
    }
}

static void draw_table(lv_obj_t *tile, const dash_tile_t *t, bool on, const ink_t *k)
{
    head(tile, t->icon, on ? k->accent : k->icon, t->title, k->text);
    spacer(tile);
    line(tile, TH_FONT_TITLE, k->text, t->value);
    line(tile, TH_FONT_BODY, k->text2, t->sub);
    if (t->progress >= 0) {
        bar(tile, t->progress, k->accent);
    }
}

static void draw_weather(lv_obj_t *tile, const dash_tile_t *t, const ink_t *k)
{
    // As many days as the Manager's preview shows for this width
    int n = t->w >= 4 ? 6 : t->w == 3 ? 5 : t->w == 2 ? 3 : 0;
    if (n > t->ndays) {
        n = t->ndays;
    }
    bool stacked = t->h >= 2;
    lv_obj_t *outer = box(tile);
    lv_obj_set_size(outer, LV_PCT(100), LV_PCT(100));
    lv_obj_set_flex_flow(outer, stacked ? LV_FLEX_FLOW_COLUMN : LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(outer, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(outer, TH_SPACE_LG, 0);

    lv_obj_t *now = box(outer);
    lv_obj_set_size(now, n == 0 || stacked ? LV_PCT(100) : LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(now, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(now, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(now, TH_SPACE_MD, 0);
    text(now, F_WICON, k->accent, icon_for(t->icon));
    lv_obj_t *col = box(now);
    lv_obj_set_size(col, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    if (n == 0 || stacked) {
        lv_obj_set_width(col, 1);
        lv_obj_set_flex_grow(col, 1);
    }
    lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
    text(col, F_VALUE, k->text, t->value);
    lv_obj_t *s = text(col, TH_FONT_BODY, k->text2, t->sub);
    if (n == 0 || stacked) {
        lv_obj_set_width(s, LV_PCT(100));
        lv_label_set_long_mode(s, LV_LABEL_LONG_MODE_DOTS);
    }
    if (n == 0) {
        return;
    }

    lv_obj_t *days = box(outer);
    lv_obj_set_height(days, LV_SIZE_CONTENT);
    if (stacked) {
        lv_obj_set_width(days, LV_PCT(100));
    } else {
        lv_obj_set_width(days, 1);
        lv_obj_set_flex_grow(days, 1);
    }
    lv_obj_set_flex_flow(days, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(days, LV_FLEX_ALIGN_SPACE_AROUND, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    for (int i = 0; i < n; i++) {
        const dash_day_t *d = &t->days[i];
        lv_obj_t *c = box(days);
        lv_obj_set_size(c, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(c, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(c, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_row(c, TH_SPACE_XS / 2, 0);
        text(c, TH_FONT_CAPTION, k->text2, d->d);
        text(c, F_ICON, k->icon, icon_for(d->icon));
        lv_obj_t *r = box(c);
        lv_obj_set_size(r, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(r, LV_FLEX_FLOW_ROW);
        lv_obj_set_style_pad_column(r, TH_SPACE_XS, 0);
        char buf[16];
        snprintf(buf, sizeof(buf), "%s\xC2\xB0", d->hi);
        text(r, TH_FONT_CAPTION, k->text, d->hi[0] ? buf : "");
        snprintf(buf, sizeof(buf), "%s\xC2\xB0", d->lo);
        text(r, TH_FONT_CAPTION, th.text3, d->lo[0] ? buf : "");
    }
}

// ------------------------------------------------------------------ tiles

static bool interactive(const dash_tile_t *t)
{
    return !t->na && (t->style == DASH_STYLE_TOGGLE || t->style == DASH_STYLE_BUTTON ||
                      t->style == DASH_STYLE_TABLE || t->can_level);
}

static void draw_tile(int i)
{
    const dash_t *m = dash_model();
    const dash_tile_t *t = &m->tiles[i];
    lv_obj_t *tile = s_tiles[i];
    lv_obj_clean(tile);

    bool flipped = (s_flip_mask >> i) & 1u;
    bool on = t->on != flipped;
    // Stale (restored at boot, or the Manager went quiet) and unavailable
    // tiles draw in the dim ink rather than at reduced opacity: opacity on a
    // container renders every child through a layer (CLAUDE.md).
    bool dim = t->na || m->restored;
    ink_t k = {
        .text = dim ? th.text3 : th.text,
        .text2 = dim ? th.text3 : th.text2,
        .icon = dim ? th.text3 : th.text2,
        .accent = dim ? th.text3 : th.accent,
    };
    bool lit = on && !t->na && (t->style == DASH_STYLE_TOGGLE || t->style == DASH_STYLE_TABLE);
    lv_obj_set_style_bg_color(tile, lit ? th.accent_soft : th.card, 0);
    lv_obj_set_style_border_color(tile, lit && !m->restored ? th.accent : th.border, 0);
    if (interactive(t)) {
        lv_obj_add_flag(tile, LV_OBJ_FLAG_CLICKABLE);
    } else {
        lv_obj_remove_flag(tile, LV_OBJ_FLAG_CLICKABLE);
    }
    lv_obj_set_flex_align(tile, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);

    switch (t->style) {
    case DASH_STYLE_TOGGLE:
    case DASH_STYLE_BUTTON:
        draw_toggle(tile, t, on, &k);
        break;
    case DASH_STYLE_WEATHER:
        draw_weather(tile, t, &k);
        break;
    case DASH_STYLE_EVENT:
        draw_event(tile, t, &k);
        break;
    case DASH_STYLE_CLOCK:
        draw_clock(tile, t, &k);
        break;
    case DASH_STYLE_TABLE:
        draw_table(tile, t, on, &k);
        break;
    case DASH_STYLE_VALUE:
        draw_value(tile, t, &k);
        break;
    default:
        head(tile, "dot", th.text3, t->title, th.text3);
        break;
    }
}

static void level_open(int i);
static void post_tap(int i, const char *action, int value);

static void tile_event(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    const dash_t *m = dash_model();
    if (i >= m->count) {
        return;
    }
    const dash_tile_t *t = &m->tiles[i];
    if (lv_event_get_code(e) == LV_EVENT_LONG_PRESSED) {
        if (t->can_level && !t->na) {
            level_open(i);
        }
        return;
    }
    // LV_EVENT_SHORT_CLICKED: not after a long press
    if (t->na || !(t->style == DASH_STYLE_TOGGLE || t->style == DASH_STYLE_BUTTON ||
                   t->style == DASH_STYLE_TABLE)) {
        return;
    }
    if (t->style == DASH_STYLE_TOGGLE) {
        // Flip it now; the Manager's update (or FLIP_HOLD_MS) settles it
        s_flip_mask ^= 1u << i;
        s_flip_at[i] = lv_tick_get();
        draw_tile(i);
    }
    post_tap(i, "tap", -1);
}

static void build_all(void)
{
    const dash_t *m = dash_model();
    for (int i = 0; i < DASH_MAX_TILES; i++) {
        if (s_tiles[i] != NULL) {
            lv_obj_delete(s_tiles[i]);
            s_tiles[i] = NULL;
        }
    }
    s_flip_mask = 0;
    bool any = m->loaded && m->count > 0;
    if (any) {
        lv_obj_add_flag(s_empty, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_remove_flag(s_empty, LV_OBJ_FLAG_HIDDEN);
    }
    if (!any) {
        return;
    }
    int W = lv_display_get_horizontal_resolution(NULL);
    int H = lv_display_get_vertical_resolution(NULL) - TH_NAV_HEIGHT;
    int cw = (W - GAP * (m->cols + 1)) / m->cols;
    int ch = (H - GAP * (m->rows + 1)) / m->rows;
    for (int i = 0; i < m->count; i++) {
        const dash_tile_t *t = &m->tiles[i];
        lv_obj_t *tile = lv_obj_create(s_page);
        lv_obj_remove_style_all(tile);
        lv_obj_remove_flag(tile, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(tile, LV_OBJ_FLAG_IGNORE_LAYOUT);
        lv_obj_set_pos(tile, GAP + t->x * (cw + GAP), GAP + t->y * (ch + GAP));
        lv_obj_set_size(tile, t->w * cw + (t->w - 1) * GAP, t->h * ch + (t->h - 1) * GAP);
        lv_obj_set_style_radius(tile, TH_RADIUS_MD, 0);
        lv_obj_set_style_bg_opa(tile, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(tile, th.pressed, LV_STATE_PRESSED);
        lv_obj_set_style_border_width(tile, 1, 0);
        lv_obj_set_style_pad_ver(tile, TH_SPACE_MD, 0);
        lv_obj_set_style_pad_hor(tile, TH_SPACE_MD + TH_S(2), 0);
        lv_obj_set_style_pad_row(tile, TH_S(2), 0);
        lv_obj_set_flex_flow(tile, LV_FLEX_FLOW_COLUMN);
        lv_obj_add_event_cb(tile, tile_event, LV_EVENT_SHORT_CLICKED, (void *)(intptr_t)i);
        lv_obj_add_event_cb(tile, tile_event, LV_EVENT_LONG_PRESSED, (void *)(intptr_t)i);
        s_tiles[i] = tile;
        draw_tile(i);
    }
}

// ------------------------------------------------------------------ level popup

static void level_close(void)
{
    if (s_level_scrim != NULL) {
        lv_obj_delete(s_level_scrim);
        s_level_scrim = NULL;
        s_level_pct = NULL;
    }
}

static void level_scrim_clicked(lv_event_t *e)
{
    if (lv_event_get_target(e) == lv_event_get_current_target(e)) {
        level_close();  // a tap outside the card
    }
}

static void level_done_clicked(lv_event_t *e)
{
    (void)e;
    level_close();
}

static void level_slider_event(lv_event_t *e)
{
    lv_obj_t *s = lv_event_get_target_obj(e);
    int v = lv_slider_get_value(s);
    if (lv_event_get_code(e) == LV_EVENT_VALUE_CHANGED) {
        lv_label_set_text_fmt(s_level_pct, "%d%%", v);
        return;
    }
    int i = dash_find(s_level_tile);  // RELEASED: send it
    if (i >= 0) {
        post_tap(i, "level", v);
    }
}

static void level_open(int i)
{
    level_close();
    const dash_tile_t *t = &dash_model()->tiles[i];
    strlcpy(s_level_tile, t->id, sizeof(s_level_tile));
    int level = t->level >= 0 ? t->level : (t->on ? 100 : 0);

    lv_obj_t *scrim = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(scrim);
    lv_obj_remove_flag(scrim, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(scrim, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(scrim, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(scrim, LV_OPA_50, 0);
    lv_obj_add_flag(scrim, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(scrim, level_scrim_clicked, LV_EVENT_CLICKED, NULL);
    s_level_scrim = scrim;

    lv_obj_t *card = box(scrim);
    lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);  // a tap on the card is not a tap outside
    lv_obj_set_size(card, TH_S(420), LV_SIZE_CONTENT);
    lv_obj_center(card);
    lv_obj_set_style_bg_color(card, th.surface, 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, TH_RADIUS_MD, 0);
    lv_obj_set_style_border_color(card, th.border, 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_pad_all(card, TH_SPACE_XL, 0);
    lv_obj_set_style_pad_row(card, TH_SPACE_LG, 0);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(card, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    lv_obj_t *r = row(card, TH_SPACE_SM);
    text(r, F_ICON, th.accent, icon_for(t->icon));
    lv_obj_t *title = text(r, TH_FONT_TITLE, th.text, t->title);
    lv_obj_set_width(title, 1);
    lv_obj_set_flex_grow(title, 1);
    lv_label_set_long_mode(title, LV_LABEL_LONG_MODE_DOTS);
    s_level_pct = text(r, F_VALUE, th.text, "");
    lv_label_set_text_fmt(s_level_pct, "%d%%", level);

    // The Light page's DwSlider recipe, in a knob-high strip so the knob
    // overhanging the 12 px track does not crowd its neighbours
    lv_obj_t *strip = box(card);
    lv_obj_set_size(strip, LV_PCT(100), TH_S(42));
    lv_obj_set_style_pad_hor(strip, TH_S(21), 0);  // the knob at 0 and 100
    lv_obj_t *s = lv_slider_create(strip);
    lv_obj_set_size(s, LV_PCT(100), TH_S(12));
    lv_obj_center(s);
    lv_slider_set_range(s, 0, 100);
    lv_slider_set_value(s, level, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(s, th.pressed, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(s, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s, th.accent, LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(s, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_radius(s, LV_RADIUS_CIRCLE, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(s, th.accent, LV_PART_KNOB);
    lv_obj_set_style_bg_opa(s, LV_OPA_COVER, LV_PART_KNOB);
    lv_obj_set_style_radius(s, LV_RADIUS_CIRCLE, LV_PART_KNOB);
    lv_obj_set_style_pad_all(s, TH_S(15), LV_PART_KNOB);
    lv_obj_set_style_bg_color(s, th.accent_pressed, LV_PART_KNOB | LV_STATE_PRESSED);
    lv_obj_add_event_cb(s, level_slider_event, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(s, level_slider_event, LV_EVENT_RELEASED, NULL);

    lv_obj_t *done = ui_pill_button(card, "Done", th.accent, true);
    lv_obj_set_width(done, TH_S(120));
    lv_obj_add_event_cb(done, level_done_clicked, LV_EVENT_CLICKED, NULL);
}

// ------------------------------------------------------------------ Manager calls

typedef struct {
    char url[DASH_URL_MAX + 24];
    char *body;
    char tile[sizeof(((dash_tile_t *)0)->id)];
    bool hello;
} call_t;

// The Manager's error text: {"message": ...} or FastAPI's {"detail": ...}.
static void reason(const char *reply, int status, char *out, size_t cap)
{
    cJSON *r = cJSON_Parse(reply);
    const cJSON *m = cJSON_GetObjectItemCaseSensitive(r, "message");
    if (!cJSON_IsString(m)) {
        m = cJSON_GetObjectItemCaseSensitive(r, "detail");
    }
    if (cJSON_IsString(m) && m->valuestring[0] != '\0') {
        snprintf(out, cap, "%s", m->valuestring);
    } else {
        snprintf(out, cap, "Dune Weaver Manager answered %d.", status);
    }
    cJSON_Delete(r);
}

static void call_job(void *arg)
{
    call_t *c = arg;
    char reply[256];
    int status = dwm_post_json(c->url, c->body, reply, sizeof(reply), TAP_TIMEOUT_MS);
    bool ok = status >= 200 && status < 300;
    char msg[224] = "";
    if (!ok && !c->hello) {
        if (status < 0) {
            snprintf(msg, sizeof(msg), "Couldn't reach Dune Weaver Manager. Is it running?");
        } else {
            reason(reply, status, msg, sizeof(msg));
        }
        ESP_LOGW(TAG, "tap %s: %d %s", c->tile, status, msg);
    }
    lvgl_port_lock(0);
    if (c->hello) {
        s_hello_busy = false;
        // Answered: the Manager is sending everything. Not: wait longer next time.
        s_hello_wait = ok ? 30 * 1000 : (s_hello_wait * 2 > HELLO_MAX_MS ? HELLO_MAX_MS : s_hello_wait * 2);
        s_next_hello = lv_tick_get() + s_hello_wait;
    } else if (!ok) {
        int i = dash_find(c->tile);
        if (i >= 0 && ((s_flip_mask >> i) & 1u)) {
            s_flip_mask &= ~(1u << i);
            draw_tile(i);
        }
        ui_show_error(msg);
    }
    lvgl_port_unlock();
    free(c->body);
    free(c);
}

static bool submit_call(const char *route, cJSON *body, const char *tile, bool hello)
{
    const dash_t *m = dash_model();
    call_t *c = calloc(1, sizeof(*c));
    char *json = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    if (c == NULL || json == NULL) {
        free(c);
        free(json);
        return false;
    }
    snprintf(c->url, sizeof(c->url), "%s%s", m->manager, route);
    c->body = json;
    c->hello = hello;
    strlcpy(c->tile, tile != NULL ? tile : "", sizeof(c->tile));
    // The fast lane: a tap must not wait behind a 45 s SD fetch on the slow
    // one, and TAP_TIMEOUT_MS keeps it from holding up Stop for long.
    if (jobs_submit_fast(call_job, c) != ESP_OK) {
        free(c->body);
        free(c);
        return false;
    }
    return true;
}

static void post_tap(int i, const char *action, int value)
{
    const dash_t *m = dash_model();
    const dash_tile_t *t = &m->tiles[i];
    if (m->manager[0] == '\0') {
        s_flip_mask &= ~(1u << i);
        draw_tile(i);
        ui_show_error("This dashboard doesn't know where Dune Weaver Manager is. Open the "
                      "Manager's Dashboard page in a browser once (or set PUBLIC_URL), then try again.");
        return;
    }
    cJSON *b = cJSON_CreateObject();
    cJSON_AddStringToObject(b, "tile", t->id);
    cJSON_AddStringToObject(b, "action", action);
    if (value >= 0) {
        cJSON_AddNumberToObject(b, "value", value);
    }
    if (!submit_call("/api/dash/tap", b, t->id, false)) {
        s_flip_mask &= ~(1u << i);
        draw_tile(i);
        ui_show_error("The panel is busy right now. Try that again in a moment.");
    }
}

// Once a second: settle optimistic toggles nobody confirmed, notice a quiet
// Manager, and ask for a resend while the layout is stale.
static void tick(lv_timer_t *timer)
{
    (void)timer;
    dash_t *m = dash_model();
    uint32_t now = lv_tick_get();
    for (int i = 0; i < m->count; i++) {
        if (((s_flip_mask >> i) & 1u) && lv_tick_elaps(s_flip_at[i]) > FLIP_HOLD_MS) {
            s_flip_mask &= ~(1u << i);
            draw_tile(i);
        }
    }
    if (m->loaded && !m->restored && s_last_contact != 0 &&
        lv_tick_elaps(s_last_contact) > QUIET_MS) {
        ESP_LOGW(TAG, "nothing from the Manager for %d s: dimming", QUIET_MS / 1000);
        m->restored = true;
        s_hello_wait = HELLO_FIRST_MS;
        s_next_hello = now;
        for (int i = 0; i < m->count; i++) {
            draw_tile(i);
        }
    }
    if (m->loaded && m->restored && m->manager[0] != '\0' && !s_hello_busy &&
        (int32_t)(now - s_next_hello) >= 0) {
        cJSON *b = cJSON_CreateObject();
        cJSON_AddNumberToObject(b, "rev", m->rev);
        s_hello_busy = submit_call("/api/dash/hello", b, NULL, true);
        if (!s_hello_busy) {
            s_next_hello = now + s_hello_wait;
        }
    }
}

// ------------------------------------------------------------------ public

void page_home_changed(void)
{
    s_last_contact = lv_tick_get();
    if (s_last_contact == 0) {
        s_last_contact = 1;
    }
    bool all = false;
    uint32_t dirty = dash_take_dirty(&all);
    const dash_t *m = dash_model();
    if (all) {
        level_close();
        build_all();
        s_hello_wait = HELLO_FIRST_MS;
        ui_set_tab_visible(UI_TAB_HOME, m->loaded && m->count > 0);
        return;
    }
    for (int i = 0; i < m->count; i++) {
        if ((dirty >> i) & 1u) {
            s_flip_mask &= ~(1u << i);  // the Manager has spoken for this tile
            draw_tile(i);
        }
    }
    if (s_level_pct != NULL) {
        int i = dash_find(s_level_tile);
        if (i < 0 || m->tiles[i].na) {
            level_close();
        }
    }
}

bool page_home_has_tiles(void)
{
    const dash_t *m = dash_model();
    return m->loaded && m->count > 0;
}

lv_obj_t *page_home_create(lv_obj_t *parent)
{
    s_page = ui_page_root(parent);
    s_empty = ui_empty_state(s_page, TH_ICON_HOME, "No dashboard yet",
                             "Build one in Dune Weaver Manager, under Dashboard.");
    if (dash_restore("/sdcard/" DASH_FILE_REL)) {
        ESP_LOGI(TAG, "restored a %d-tile dashboard (rev %d) from the card", dash_model()->count,
                 dash_model()->rev);
    }
    bool all;
    dash_take_dirty(&all);
    build_all();
    s_next_hello = lv_tick_get() + HELLO_FIRST_MS;
    lv_timer_create(tick, 1000, NULL);
    return s_page;
}
