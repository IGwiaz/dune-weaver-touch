// Upside-down mode (fork addition). See display_flip.h.
#include "board/display_flip.h"

#include <string.h>

static volatile bool s_flip;
static lv_display_t *s_disp;
static void (*s_on_change)(bool on);

void display_flip_reverse(void *px, size_t n, uint32_t px_size)
{
    if (n < 2) {
        return;
    }
    if (px_size == 2 && (n % 2) == 0 && ((uintptr_t)px & 3) == 0) {
        // RGB565, two pixels per word: reverse the words and swap their halves.
        // Word-wide through the PSRAM cache, the frame is one read and one write.
        uint32_t *a = px;
        uint32_t *b = a + n / 2 - 1;
        while (a < b) {
            uint32_t x = *a, y = *b;
            *a++ = (y >> 16) | (y << 16);
            *b-- = (x >> 16) | (x << 16);
        }
        if (a == b) {
            *a = (*a >> 16) | (*a << 16);
        }
        return;
    }
    uint8_t *a = px;
    uint8_t *b = a + (n - 1) * px_size;
    uint8_t tmp[8];
    if (px_size > sizeof(tmp)) {
        return;
    }
    while (a < b) {
        memcpy(tmp, a, px_size);
        memcpy(a, b, px_size);
        memcpy(b, tmp, px_size);
        a += px_size;
        b -= px_size;
    }
}

static void on_flush_start(lv_event_t *e)
{
    if (!s_flip) {
        return;
    }
    lv_display_t *d = lv_event_get_user_data(e);
    const lv_area_t *a = lv_event_get_param(e);
    lv_draw_buf_t *buf = lv_display_get_buf_active(d);
    int32_t w = lv_display_get_horizontal_resolution(d);
    int32_t h = lv_display_get_vertical_resolution(d);
    if (buf == NULL || a == NULL || a->x1 != 0 || a->y1 != 0 || a->x2 != w - 1 || a->y2 != h - 1) {
        return;  // not a whole frame: only FULL mode is supported
    }
    uint32_t px = lv_color_format_get_size(buf->header.cf);
    if (px == 0 || buf->header.stride != (uint32_t)w * px) {
        return;  // padded rows would need a row-wise turn; the panel has none
    }
    display_flip_reverse(buf->data, (size_t)w * (size_t)h, px);
}

void display_flip_attach(lv_display_t *disp)
{
    if (lv_display_get_render_mode(disp) != LV_DISPLAY_RENDER_MODE_FULL) {
        LV_LOG_WARN("display_flip: render mode is not FULL, upside-down mode is off");
        return;
    }
    s_disp = disp;
    lv_display_add_event_cb(disp, on_flush_start, LV_EVENT_FLUSH_START, disp);
}

void display_flip_set(bool on)
{
    bool changed = on != s_flip;
    s_flip = on && s_disp != NULL;
    if (s_disp != NULL) {
        lv_obj_invalidate(lv_display_get_screen_active(s_disp));  // FULL mode: the whole frame
    }
    if (changed && s_on_change != NULL) {
        s_on_change(s_flip);
    }
}

bool display_flip_get(void)
{
    return s_flip;
}

void display_flip_on_change(void (*cb)(bool on))
{
    s_on_change = cb;
}

void display_flip_point(int32_t *x, int32_t *y, int32_t w, int32_t h)
{
    if (s_flip) {
        *x = w - 1 - *x;
        *y = h - 1 - *y;
    }
    // GT911 can report the very edge (x == w); keep it on the screen
    *x = *x < 0 ? 0 : *x >= w ? w - 1 : *x;
    *y = *y < 0 ? 0 : *y >= h ? h - 1 : *y;
}
