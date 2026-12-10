// Dune Weaver Manager client (fork addition): the panel's one outgoing call to
// the Manager, used by the Home dashboard to post taps (page_home.c).
//
// BLOCKING: call from a jobs worker only, never from the LVGL task.
#pragma once

#include <stddef.h>

// POST `body` (JSON) to `url`; up to `cap - 1` bytes of the reply land in
// `reply` (NUL-terminated, may be NULL). Returns the HTTP status, or -1 when
// nothing answered (refused, unreachable, timed out).
int dwm_post_json(const char *url, const char *body, char *reply, size_t cap, int timeout_ms);
