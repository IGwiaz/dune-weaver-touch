// Upside-down mode (fork addition): the whole screen turned 180 degrees, for a
// panel mounted with its cable at the top. A setting (Control > This screen,
// or the Manager's Devices page over /dwm/screen), applied live.
//
// How: the display runs LVGL in FULL render mode (display.c full_refresh,
// avoid_tearing), so every frame is the whole screen rendered into the frame
// buffer the panel is NOT showing. Just before LVGL hands that buffer over
// (LV_EVENT_FLUSH_START) a 180-degree turn is one in-place reversal of its
// pixels: one pass over PSRAM, no second buffer and nothing in the bounce
// buffer ISR (whose timing CLAUDE.md says has no slack on the CrowPanel). The
// next frame is rendered from scratch, so a reversed buffer is never read.
// The RGB driver's own esp_lcd_panel_mirror() cannot do this: it only acts
// when it copies a separate draw buffer in, and here LVGL draws in place.
// Touch is turned with it, in the touch poll task.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "lvgl.h"

// Hook a display (LVGL lock held). Does nothing unless its render mode is FULL.
void display_flip_attach(lv_display_t *disp);

// Turn it (LVGL lock held: redraws at once). Not saved: see settings flip_180.
void display_flip_set(bool on);
bool display_flip_get(void);

// Called after a change, from whichever task made it (with the LVGL lock),
// so a page can move its switch. One listener.
void display_flip_on_change(void (*cb)(bool on));

// Raw panel coordinates -> what the user touched. Any task.
void display_flip_point(int32_t *x, int32_t *y, int32_t w, int32_t h);

// Reverse `n` pixels of `px_size` bytes in place: a 180-degree turn of a
// tightly packed frame. Exposed for the host test.
void display_flip_reverse(void *px, size_t n, uint32_t px_size);
