// Dune Weaver Manager API (fork addition, not in upstream dune-weaver-touch).
//
// Lets the Dune Weaver Manager Docker app keep this panel's pattern card in
// step with the table over WiFi, so the TF card never has to come out:
//
//   GET    /dwm/info                     what this panel is and what its card holds
//   GET    /dwm/list                     names in /sdcard/previews (JSON)
//   POST   /dwm/file?path=<rel>          write a file (raw body), atomically
//   DELETE /dwm/file?path=<rel>          delete a file
//   POST   /dwm/reload                   re-read the card: Browse list and tiles
//   POST   /dwm/dash                     the Home dashboard's layout (API 2)
//   POST   /dwm/dash/values              changed tile values; 409 = send the layout
//   POST   /dwm/screen                   {"flip": bool, "home_after": s}: upside-down
//                                        mode (API 3), back to Home after (API 4)
//   POST   /dwm/alert                    show an alert, or {"clear": true} (API 4)
//
// Only two kinds of file can be written: patterns.json (must parse as a JSON
// array) and previews/<name>.bin (must be exactly 45,000 bytes). Nothing else
// on the card, and nothing outside /sdcard, is reachable. The dashboard
// layout is kept on the card too (dash.json, written only by /dwm/dash) so a
// restart can draw it straight away; app/dash.h describes both bodies.
#pragma once

#include "esp_err.h"
#include "esp_http_server.h"

#define DWM_API_VERSION 4   // 2: the Home dashboard; 3: upside-down mode; 4: alerts, back to Home

// Number of URI handlers this module registers (for httpd max_uri_handlers).
#define DWM_API_HANDLERS 9

// Called by ota_init() once the panel's HTTP server is up.
esp_err_t dwm_api_register(httpd_handle_t server);
