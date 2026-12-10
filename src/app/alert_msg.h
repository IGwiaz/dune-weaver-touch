// Alerts on the panel (fork addition, Dune Weaver Manager): what /dwm/alert
// carries, as plain data. The Manager owns the queue (Home Assistant events,
// a text helper, its own API); the panel shows the one it is sent, on top of
// everything, and posts the tap back to {manager}/api/alert/tap.
//
//   {"id":"door","title":"Front door","message":"Someone is at the door",
//    "icon":"person","level":"info|warning|alert","buttons":["Unlock","Ignore"],
//    "more":1,"manager":"http://host:1111"}
//   {"clear":true}
//
// No LVGL here, so the host test can check it.
#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "cJSON.h"

#define ALERT_MAX_BUTTONS 3

typedef enum { ALERT_INFO = 0, ALERT_WARNING, ALERT_CRITICAL } alert_level_t;

typedef struct {
    char id[25];              // "" = clear
    char title[64];
    char message[320];
    char icon[12];            // the dashboard's icon keys
    alert_level_t level;
    int nbuttons;
    char buttons[ALERT_MAX_BUTTONS][28];
    int more;                 // others waiting behind this one
    char manager[128];        // where taps go ("" = the dashboard's)
} alert_t;

// 0 and *out filled (id "" for a clear), or -1 with err set.
int alert_parse(const cJSON *root, alert_t *out, char *err, size_t err_len);
