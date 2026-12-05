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
//
// Only two kinds of file can be written: patterns.json (must parse as a JSON
// array) and previews/<name>.bin (must be exactly 45,000 bytes). Nothing else
// on the card, and nothing outside /sdcard, is reachable.
#pragma once

#include "esp_err.h"
#include "esp_http_server.h"

#define DWM_API_VERSION 1

// Number of URI handlers this module registers (for httpd max_uri_handlers).
#define DWM_API_HANDLERS 5

// Called by ota_init() once the panel's HTTP server is up.
esp_err_t dwm_api_register(httpd_handle_t server);
