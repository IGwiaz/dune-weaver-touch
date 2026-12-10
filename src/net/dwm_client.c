// Dune Weaver Manager client (fork addition). See dwm_client.h.
//
// Plain HTTP on the LAN like everything else the panel speaks except the
// update check: no TLS session, so nothing comes out of internal RAM beyond
// the client's own buffers.
#include "net/dwm_client.h"

#include <string.h>

#include "esp_http_client.h"
#include "esp_log.h"

static const char *TAG = "dwm_client";

int dwm_post_json(const char *url, const char *body, char *reply, size_t cap, int timeout_ms)
{
    if (reply != NULL && cap > 0) {
        reply[0] = '\0';
    }
    const esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = timeout_ms,
        .disable_auto_redirect = true,
        .buffer_size = 1024,
        .buffer_size_tx = 512,
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (c == NULL) {
        return -1;
    }
    int len = (int)strlen(body);
    esp_http_client_set_method(c, HTTP_METHOD_POST);
    esp_http_client_set_header(c, "Content-Type", "application/json");
    int status = -1;
    if (esp_http_client_open(c, len) != ESP_OK) {
        ESP_LOGW(TAG, "no answer from %s", url);
        esp_http_client_cleanup(c);
        return -1;
    }
    if (esp_http_client_write(c, body, len) == len && esp_http_client_fetch_headers(c) >= 0) {
        status = esp_http_client_get_status_code(c);
        size_t got = 0;
        while (reply != NULL && got + 1 < cap) {
            int n = esp_http_client_read(c, reply + got, (int)(cap - 1 - got));
            if (n <= 0) {
                break;
            }
            got += (size_t)n;
        }
        if (reply != NULL && cap > 0) {
            reply[got] = '\0';
        }
    }
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    return status;
}
