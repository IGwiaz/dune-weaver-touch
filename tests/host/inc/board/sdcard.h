#pragma once
#include <stdbool.h>
#include "esp_err.h"
// The test's card lives in a temp folder (set by run.sh).
#ifndef SDCARD_MOUNT
#error "build with -DSDCARD_MOUNT=\"/tmp/...\""
#endif
esp_err_t sdcard_mount(void);
bool sdcard_mounted(void);
