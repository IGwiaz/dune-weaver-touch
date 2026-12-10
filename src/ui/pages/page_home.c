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
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_lvgl_port.h"

#include "../../app/alert_msg.h"
#include "../../app/dash.h"
#include "../../app/jobs.h"
#include "../../net/dwm_client.h"
#include "../screen_sleep.h"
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
static lv_obj_t *s_level_scrim;            // the hold popup: brightness, colour, whites
static char s_level_tile[sizeof(((dash_tile_t *)0)->id)];
static lv_obj_t *s_level_pct;
static lv_obj_t *s_level_icon;
static lv_obj_t *s_wheel_img;
static lv_obj_t *s_wheel_mark;
static lv_image_dsc_t s_wheel_dsc;         // built once, on the first colour popup
static int s_wheel_w, s_wheel_h;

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
    bool dim;
} ink_t;

static void draw_toggle(lv_obj_t *tile, const dash_tile_t *t, bool on, const ink_t *k)
{
    // A light that is on shows its own colour (the Manager sends it as swatch)
    lv_color_t ic = !on ? k->icon : (t->has_swatch && !k->dim) ? lv_color_hex(t->swatch) : k->accent;
    head(tile, t->icon, ic, NULL, k->text);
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
                      t->style == DASH_STYLE_TABLE || t->can_level || t->can_color || t->can_temp);
}

// Hold opens the popup: brightness, and colour or whites where the light has them
static bool holdable(const dash_tile_t *t)
{
    return !t->na && (t->can_level || t->can_color || t->can_temp);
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
        .dim = dim,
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
static void post_action(int i, const char *action, cJSON *value);

static void tile_event(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    const dash_t *m = dash_model();
    if (i >= m->count) {
        return;
    }
    const dash_tile_t *t = &m->tiles[i];
    if (lv_event_get_code(e) == LV_EVENT_LONG_PRESSED) {
        if (holdable(t)) {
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
    post_action(i, "tap", NULL);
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

// ------------------------------------------------------------------ hold popup
// Brightness for anything dimmable; for lights that can, a hue/saturation
// wheel, colour presets and whites. Each choice is sent as it is made. The
// presets match the Manager's (app/dashboard.py COLOR_PRESETS/WHITE_PRESETS).

static const struct {
    int16_t h;
    int8_t s;
    uint32_t rgb;  // the swatch: HSV at full value
} COLOR_PRESETS[] = {
    {0, 100, 0xff0000}, {30, 100, 0xff8000}, {55, 100, 0xffea00}, {120, 100, 0x00ff00},
    {180, 100, 0x00ffff}, {230, 100, 0x002bff}, {275, 100, 0x9500ff}, {320, 70, 0xff4dc4},
};
static const struct {
    int kelvin;
    const char *name;
    uint32_t rgb;  // black-body approximation, as the Manager's browser view draws it
} WHITE_PRESETS[] = {{2700, "Warm", 0xffa757}, {4000, "Neutral", 0xffcea6}, {6500, "Cool", 0xfffefa}};

#define WHEEL_D TH_S(180)
#define SWATCH_D TH_S(36)
#define MARK_D TH_S(22)

static lv_color_t hsv(float h, float s)
{
    // HSV at full value: what Home Assistant's hs_color means
    float c = s, hp = fmodf(h, 360.0f) / 60.0f;
    float x = c * (1.0f - fabsf(fmodf(hp, 2.0f) - 1.0f));
    float r = 0, g = 0, b = 0;
    if (hp < 1) { r = c; g = x; }
    else if (hp < 2) { r = x; g = c; }
    else if (hp < 3) { g = c; b = x; }
    else if (hp < 4) { g = x; b = c; }
    else if (hp < 5) { r = x; b = c; }
    else { r = c; b = x; }
    float m = 1.0f - c;
    return lv_color_make((uint8_t)((r + m) * 255.0f + 0.5f), (uint8_t)((g + m) * 255.0f + 0.5f),
                         (uint8_t)((b + m) * 255.0f + 0.5f));
}

// The wheel, drawn once into PSRAM: hue round the rim (0 = red at the top,
// clockwise, as the browser's conic gradient), saturation out from the white
// centre. RGB565 plus an alpha plane (RGB565A8), so its anti-aliased edge
// sits on whatever is behind it. Drawn TH_SQUARE_W wide so it is round on
// the glass of non-square-pixel panels. ~95 KB at 800x480, kept for reuse.
static bool wheel_build(void)
{
    if (s_wheel_dsc.data != NULL) {
        return true;
    }
    int h = WHEEL_D, w = TH_SQUARE_W(WHEEL_D);
    size_t n = (size_t)w * (size_t)h;
    uint8_t *buf = heap_caps_malloc(n * 3, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        buf = malloc(n * 3);
    }
    if (buf == NULL) {
        return false;
    }
    uint16_t *px = (uint16_t *)buf;
    uint8_t *alpha = buf + n * 2;
    float rx = w / 2.0f, ry = h / 2.0f;
    for (int y = 0; y < h; y++) {
        float ny = (y + 0.5f - ry) / ry;
        for (int x = 0; x < w; x++) {
            float nx = (x + 0.5f - rx) / rx;
            float r = sqrtf(nx * nx + ny * ny);
            float cover = (1.0f - r) * ry + 0.5f;  // one pixel of edge blend
            size_t i = (size_t)y * (size_t)w + (size_t)x;
            if (cover <= 0.0f) {
                px[i] = 0;
                alpha[i] = 0;
                continue;
            }
            float hue = atan2f(nx, -ny) * (180.0f / 3.14159265f);
            if (hue < 0) {
                hue += 360.0f;
            }
            lv_color_t c = hsv(hue, r > 1.0f ? 1.0f : r);
            px[i] = (uint16_t)(((c.red >> 3) << 11) | ((c.green >> 2) << 5) | (c.blue >> 3));
            alpha[i] = cover >= 1.0f ? 255 : (uint8_t)(cover * 255.0f);
        }
    }
    s_wheel_w = w;
    s_wheel_h = h;
    memset(&s_wheel_dsc, 0, sizeof(s_wheel_dsc));
    s_wheel_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    s_wheel_dsc.header.cf = LV_COLOR_FORMAT_RGB565A8;
    s_wheel_dsc.header.w = (uint32_t)w;
    s_wheel_dsc.header.h = (uint32_t)h;
    s_wheel_dsc.header.stride = (uint32_t)w * 2;  // of the colour plane; the alpha plane follows
    s_wheel_dsc.data_size = (uint32_t)(n * 3);
    s_wheel_dsc.data = buf;
    return true;
}

static void wheel_place(int hue, int sat)
{
    if (s_wheel_mark == NULL) {
        return;
    }
    float a = hue * (3.14159265f / 180.0f), r = sat / 100.0f;
    int cx = (int)(s_wheel_w / 2.0f + sinf(a) * r * s_wheel_w / 2.0f);
    int cy = (int)(s_wheel_h / 2.0f - cosf(a) * r * s_wheel_h / 2.0f);
    // the mark's box is the wheel's plus MARK_D/2 all round, so it never clips
    lv_obj_set_pos(s_wheel_mark, cx + MARK_D / 2 - TH_SQUARE_W(MARK_D) / 2, cy);
    lv_obj_set_style_bg_color(s_wheel_mark, hsv((float)hue, sat / 100.0f), 0);
    lv_obj_remove_flag(s_wheel_mark, LV_OBJ_FLAG_HIDDEN);
    if (s_level_icon != NULL) {
        lv_obj_set_style_text_color(s_level_icon, hsv((float)hue, sat / 100.0f), 0);
    }
}

static void level_close(void)
{
    if (s_level_scrim != NULL) {
        lv_obj_delete(s_level_scrim);
        s_level_scrim = NULL;
        s_level_pct = NULL;
        s_level_icon = NULL;
        s_wheel_img = NULL;
        s_wheel_mark = NULL;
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
        post_action(i, "level", cJSON_CreateNumber(v));
    }
}

static void send_colour(int hue, int sat)
{
    int i = dash_find(s_level_tile);
    if (i < 0) {
        return;
    }
    cJSON *v = cJSON_CreateObject();
    cJSON_AddNumberToObject(v, "h", hue);
    cJSON_AddNumberToObject(v, "s", sat);
    post_action(i, "color", v);
}

static void wheel_event(lv_event_t *e)
{
    lv_indev_t *indev = lv_indev_active();
    if (indev == NULL) {
        return;
    }
    lv_point_t p;
    lv_indev_get_point(indev, &p);
    lv_area_t a;
    lv_obj_get_coords(s_wheel_img, &a);
    float nx = (p.x - a.x1 + 0.5f - s_wheel_w / 2.0f) / (s_wheel_w / 2.0f);
    float ny = (p.y - a.y1 + 0.5f - s_wheel_h / 2.0f) / (s_wheel_h / 2.0f);
    float r = sqrtf(nx * nx + ny * ny);
    float hue = atan2f(nx, -ny) * (180.0f / 3.14159265f);
    int h = ((int)(hue + 360.5f)) % 360;
    int sat = (int)((r > 1.0f ? 1.0f : r) * 100.0f + 0.5f);
    wheel_place(h, sat);
    if (lv_event_get_code(e) == LV_EVENT_RELEASED) {
        send_colour(h, sat);
    }
}

static void colour_preset_clicked(lv_event_t *e)
{
    int k = (int)(intptr_t)lv_event_get_user_data(e);
    wheel_place(COLOR_PRESETS[k].h, COLOR_PRESETS[k].s);
    send_colour(COLOR_PRESETS[k].h, COLOR_PRESETS[k].s);
}

static void white_preset_clicked(lv_event_t *e)
{
    int k = (int)(intptr_t)lv_event_get_user_data(e);
    int i = dash_find(s_level_tile);
    if (s_wheel_mark != NULL) {
        lv_obj_add_flag(s_wheel_mark, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_level_icon != NULL) {
        lv_obj_set_style_text_color(s_level_icon, lv_color_hex(WHITE_PRESETS[k].rgb), 0);
    }
    if (i >= 0) {
        post_action(i, "temp", cJSON_CreateNumber(WHITE_PRESETS[k].kelvin));
    }
}

// A round touch target in a preset colour (TH_SQUARE_W keeps it round on glass)
static lv_obj_t *swatch(lv_obj_t *parent, uint32_t rgb, lv_event_cb_t cb, int k)
{
    lv_obj_t *b = box(parent);
    lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(b, TH_SQUARE_W(SWATCH_D), SWATCH_D);
    lv_obj_set_ext_click_area(b, (TH_TOUCH_TARGET - SWATCH_D) / 2);
    lv_obj_set_style_radius(b, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(b, lv_color_hex(rgb), 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(b, th.border, 0);
    lv_obj_set_style_border_width(b, 2, 0);
    lv_obj_set_style_border_color(b, th.text, LV_STATE_PRESSED);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, (void *)(intptr_t)k);
    return b;
}

// "Warm" / "Neutral" / "Cool": a pill with the white's colour as a dot
static void white_pill(lv_obj_t *parent, int k)
{
    lv_obj_t *b = box(parent);
    lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(b, LV_SIZE_CONTENT, SWATCH_D);
    lv_obj_set_ext_click_area(b, (TH_TOUCH_TARGET - SWATCH_D) / 2);
    lv_obj_set_style_radius(b, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(b, th.card, 0);
    lv_obj_set_style_bg_color(b, th.pressed, LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(b, th.border, 0);
    lv_obj_set_style_border_width(b, 1, 0);
    lv_obj_set_style_pad_left(b, TH_SPACE_SM, 0);
    lv_obj_set_style_pad_right(b, TH_SPACE_MD, 0);
    lv_obj_set_style_pad_column(b, TH_SPACE_SM, 0);
    lv_obj_set_flex_flow(b, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(b, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_t *dot = box(b);
    int d = SWATCH_D - 2 * TH_SPACE_SM;
    lv_obj_set_size(dot, TH_SQUARE_W(d), d);
    lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(dot, lv_color_hex(WHITE_PRESETS[k].rgb), 0);
    lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(dot, th.border, 0);
    lv_obj_set_style_border_width(dot, 1, 0);
    text(b, TH_FONT_BODY, th.text, WHITE_PRESETS[k].name);
    lv_obj_add_event_cb(b, white_preset_clicked, LV_EVENT_CLICKED, (void *)(intptr_t)k);
}

static lv_obj_t *wrap_row(lv_obj_t *parent)
{
    lv_obj_t *r = row(parent, TH_SPACE_SM);
    lv_obj_set_flex_flow(r, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_style_pad_row(r, TH_SPACE_SM, 0);
    return r;
}

static void level_open(int i)
{
    level_close();
    const dash_tile_t *t = &dash_model()->tiles[i];
    strlcpy(s_level_tile, t->id, sizeof(s_level_tile));
    int level = t->level >= 0 ? t->level : (t->on ? 100 : 0);
    bool colour = t->can_color && wheel_build();
    int whites = 0;
    for (size_t k = 0; t->can_temp && k < sizeof(WHITE_PRESETS) / sizeof(WHITE_PRESETS[0]); k++) {
        whites += WHITE_PRESETS[k].kelvin >= t->kmin && WHITE_PRESETS[k].kelvin <= t->kmax;
    }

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
    // 624: room for all eight colour presets in one row beside the wheel
    lv_obj_set_size(card, colour ? TH_S(624) : whites ? TH_S(460) : TH_S(420), LV_SIZE_CONTENT);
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
    s_level_icon = text(r, F_ICON, t->on && t->has_swatch ? lv_color_hex(t->swatch) : th.accent, icon_for(t->icon));
    lv_obj_t *title = text(r, TH_FONT_TITLE, th.text, t->title);
    lv_obj_set_width(title, 1);
    lv_obj_set_flex_grow(title, 1);
    lv_label_set_long_mode(title, LV_LABEL_LONG_MODE_DOTS);
    s_level_pct = text(r, F_VALUE, th.text, "");
    if (t->can_level) {
        lv_label_set_text_fmt(s_level_pct, "%d%%", level);
    }

    // Wheel on the left, everything else beside it (or just stacked, without one)
    lv_obj_t *side = card;
    if (colour) {
        lv_obj_t *body = row(card, TH_SPACE_XL);
        lv_obj_t *wbox = box(body);  // the wheel plus room for the mark at its rim
        lv_obj_set_size(wbox, s_wheel_w + MARK_D, s_wheel_h + MARK_D);
        s_wheel_img = lv_image_create(wbox);
        lv_image_set_src(s_wheel_img, &s_wheel_dsc);
        lv_obj_set_pos(s_wheel_img, MARK_D / 2, MARK_D / 2);
        lv_obj_add_flag(s_wheel_img, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(s_wheel_img, LV_OBJ_FLAG_PRESS_LOCK);  // a drag off the rim keeps steering
        lv_obj_add_event_cb(s_wheel_img, wheel_event, LV_EVENT_PRESSED, NULL);
        lv_obj_add_event_cb(s_wheel_img, wheel_event, LV_EVENT_PRESSING, NULL);
        lv_obj_add_event_cb(s_wheel_img, wheel_event, LV_EVENT_RELEASED, NULL);
        s_wheel_mark = box(wbox);
        lv_obj_set_size(s_wheel_mark, TH_SQUARE_W(MARK_D), MARK_D);
        lv_obj_set_style_radius(s_wheel_mark, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_opa(s_wheel_mark, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(s_wheel_mark, lv_color_white(), 0);
        lv_obj_set_style_border_width(s_wheel_mark, TH_S(3), 0);
        lv_obj_set_style_outline_color(s_wheel_mark, lv_color_black(), 0);
        lv_obj_set_style_outline_width(s_wheel_mark, 1, 0);
        lv_obj_set_style_outline_opa(s_wheel_mark, LV_OPA_50, 0);
        lv_obj_add_flag(s_wheel_mark, LV_OBJ_FLAG_HIDDEN);
        if (t->on && t->hue >= 0 && t->sat >= 0 && t->kelvin < 0) {
            wheel_place(t->hue, t->sat);
        }
        side = box(body);
        lv_obj_set_size(side, 1, LV_SIZE_CONTENT);
        lv_obj_set_flex_grow(side, 1);
        lv_obj_set_flex_flow(side, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_row(side, TH_SPACE_MD, 0);
        lv_obj_t *cr = wrap_row(side);
        for (size_t k = 0; k < sizeof(COLOR_PRESETS) / sizeof(COLOR_PRESETS[0]); k++) {
            swatch(cr, COLOR_PRESETS[k].rgb, colour_preset_clicked, (int)k);
        }
    }
    if (whites) {
        lv_obj_t *wr = wrap_row(side);
        for (size_t k = 0; k < sizeof(WHITE_PRESETS) / sizeof(WHITE_PRESETS[0]); k++) {
            if (WHITE_PRESETS[k].kelvin >= t->kmin && WHITE_PRESETS[k].kelvin <= t->kmax) {
                white_pill(wr, (int)k);
            }
        }
    }

    if (t->can_level) {
        // The Light page's DwSlider recipe, in a knob-high strip so the knob
        // overhanging the 12 px track does not crowd its neighbours
        lv_obj_t *strip = box(side);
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
    }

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

static bool submit_call(const char *base, const char *route, cJSON *body, const char *tile, bool hello)
{
    call_t *c = calloc(1, sizeof(*c));
    char *json = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    if (c == NULL || json == NULL) {
        free(c);
        free(json);
        return false;
    }
    snprintf(c->url, sizeof(c->url), "%s%s", base, route);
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

// value: owned (deleted here), NULL for a plain tap
static void post_action(int i, const char *action, cJSON *value)
{
    const dash_t *m = dash_model();
    const dash_tile_t *t = &m->tiles[i];
    if (m->manager[0] == '\0') {
        cJSON_Delete(value);
        s_flip_mask &= ~(1u << i);
        draw_tile(i);
        ui_show_error("This dashboard doesn't know where Dune Weaver Manager is. Open the "
                      "Manager's Dashboard page in a browser once (or set PUBLIC_URL), then try again.");
        return;
    }
    cJSON *b = cJSON_CreateObject();
    cJSON_AddStringToObject(b, "tile", t->id);
    cJSON_AddStringToObject(b, "action", action);
    if (value != NULL) {
        cJSON_AddItemToObject(b, "value", value);
    }
    if (!submit_call(m->manager, "/api/dash/tap", b, t->id, false)) {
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
        s_hello_busy = submit_call(m->manager, "/api/dash/hello", b, NULL, true);
        if (!s_hello_busy) {
            s_next_hello = now + s_hello_wait;
        }
    }
}

// ------------------------------------------------------------------ alerts
// One alert at a time, on top of everything, from the Manager (POST
// /dwm/alert; it owns the queue and sends the next when this one goes). It
// wakes the screen. Buttons and Dismiss post to {manager}/api/alert/tap and
// close it at once; the Manager decides what comes next.

static lv_obj_t *s_alert_scrim;
static alert_t s_alert;

static void alert_hide(void)
{
    if (s_alert_scrim != NULL) {
        lv_obj_delete(s_alert_scrim);
        s_alert_scrim = NULL;
    }
}

static void alert_button_clicked(lv_event_t *e)
{
    int k = (int)(intptr_t)lv_event_get_user_data(e);  // -1: Dismiss
    const char *base = s_alert.manager[0] != '\0' ? s_alert.manager : dash_model()->manager;
    cJSON *b = cJSON_CreateObject();
    cJSON_AddStringToObject(b, "id", s_alert.id);
    if (k < 0) {
        cJSON_AddBoolToObject(b, "dismiss", true);
    } else {
        cJSON_AddNumberToObject(b, "button", k);
    }
    alert_hide();
    s_alert.id[0] = '\0';
    if (base[0] == '\0') {
        cJSON_Delete(b);
        ui_show_error("This alert doesn't say where Dune Weaver Manager is, so the tap went nowhere.");
        return;
    }
    if (!submit_call(base, "/api/alert/tap", b, NULL, false)) {
        ui_show_error("The panel is busy right now. Try that again in a moment.");
    }
}

void page_home_alert_show(const alert_t *a)
{
    alert_hide();
    s_alert = *a;
    screen_sleep_wake();

    lv_color_t tone = a->level == ALERT_CRITICAL ? th.danger : th.accent;
    lv_obj_t *scrim = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(scrim);
    lv_obj_remove_flag(scrim, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(scrim, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(scrim, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(scrim, LV_OPA_60, 0);
    lv_obj_add_flag(scrim, LV_OBJ_FLAG_CLICKABLE);  // swallows taps; only the buttons close it
    s_alert_scrim = scrim;

    lv_obj_t *card = box(scrim);
    lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(card, TH_S(560), LV_SIZE_CONTENT);
    lv_obj_center(card);
    lv_obj_set_style_bg_color(card, th.surface, 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, TH_RADIUS_MD, 0);
    lv_obj_set_style_border_color(card, a->level == ALERT_INFO ? th.border : tone, 0);
    lv_obj_set_style_border_width(card, a->level == ALERT_INFO ? 1 : TH_S(2), 0);
    lv_obj_set_style_pad_all(card, TH_SPACE_XL, 0);
    lv_obj_set_style_pad_row(card, TH_SPACE_LG, 0);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);

    lv_obj_t *r = row(card, TH_SPACE_SM);
    text(r, F_ICON, tone, icon_for(a->icon[0] ? a->icon : (a->level == ALERT_INFO ? "dot" : "alert")));
    lv_obj_t *title = text(r, TH_FONT_TITLE, th.text, a->title[0] ? a->title : "Alert");
    lv_obj_set_width(title, 1);
    lv_obj_set_flex_grow(title, 1);
    lv_label_set_long_mode(title, LV_LABEL_LONG_MODE_DOTS);
    if (a->more > 0) {
        char more[24];
        snprintf(more, sizeof(more), "+%d more", a->more);
        text(r, TH_FONT_CAPTION, th.text2, more);
    }
    if (a->message[0] != '\0') {
        lv_obj_t *msg = text(card, TH_FONT_BODY, th.text, a->message);
        lv_obj_set_width(msg, LV_PCT(100));
        lv_label_set_long_mode(msg, LV_LABEL_LONG_MODE_DOTS);
        lv_obj_set_style_max_height(msg, 6 * lv_font_get_line_height(TH_FONT_BODY), 0);
    }

    lv_obj_t *br = row(card, TH_SPACE_SM);
    lv_obj_set_flex_flow(br, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_flex_align(br, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(br, TH_SPACE_SM, 0);
    for (int k = 0; k < a->nbuttons; k++) {
        lv_obj_t *b = ui_pill_button(br, a->buttons[k], th.accent, false);
        lv_obj_set_width(b, LV_SIZE_CONTENT);
        lv_obj_add_event_cb(b, alert_button_clicked, LV_EVENT_CLICKED, (void *)(intptr_t)k);
    }
    lv_obj_t *dismiss = ui_pill_button(br, "Dismiss", tone, true);
    lv_obj_set_width(dismiss, LV_SIZE_CONTENT);
    lv_obj_add_event_cb(dismiss, alert_button_clicked, LV_EVENT_CLICKED, (void *)(intptr_t)-1);
    ESP_LOGI(TAG, "alert %s: %s", a->id, a->title);
}

void page_home_alert_clear(void)
{
    alert_hide();
    s_alert.id[0] = '\0';
}

const char *page_home_alert_id(void)
{
    return s_alert_scrim != NULL ? s_alert.id : "";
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
