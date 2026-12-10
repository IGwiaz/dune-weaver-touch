// Alerts on the panel (fork addition). See alert_msg.h.
#include "app/alert_msg.h"

#include <stdio.h>
#include <string.h>

#include "app/dash.h"

int alert_parse(const cJSON *root, alert_t *out, char *err, size_t err_len)
{
    memset(out, 0, sizeof(*out));
    if (!cJSON_IsObject(root)) {
        snprintf(err, err_len, "not a JSON object");
        return -1;
    }
    if (cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "clear"))) {
        return 0;
    }
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(root, "id");
    if (!cJSON_IsString(id) || id->valuestring[0] == '\0' || strlen(id->valuestring) >= sizeof(out->id)) {
        snprintf(err, err_len, "id missing or longer than %u", (unsigned)sizeof(out->id) - 1);
        return -1;
    }
    strcpy(out->id, id->valuestring);
    dash_copy_str(out->title, sizeof(out->title), cJSON_GetObjectItemCaseSensitive(root, "title"));
    dash_copy_str(out->message, sizeof(out->message), cJSON_GetObjectItemCaseSensitive(root, "message"));
    if (out->title[0] == '\0' && out->message[0] == '\0') {
        snprintf(err, err_len, "an alert needs a title or a message");
        return -1;
    }
    dash_copy_str(out->icon, sizeof(out->icon), cJSON_GetObjectItemCaseSensitive(root, "icon"));
    const cJSON *lv = cJSON_GetObjectItemCaseSensitive(root, "level");
    if (cJSON_IsString(lv)) {
        if (strcmp(lv->valuestring, "warning") == 0) {
            out->level = ALERT_WARNING;
        } else if (strcmp(lv->valuestring, "alert") == 0 || strcmp(lv->valuestring, "critical") == 0) {
            out->level = ALERT_CRITICAL;
        }
    }
    const cJSON *b;
    cJSON_ArrayForEach(b, cJSON_GetObjectItemCaseSensitive(root, "buttons"))
    {
        if (out->nbuttons >= ALERT_MAX_BUTTONS) {
            break;
        }
        if (cJSON_IsString(b) && b->valuestring[0] != '\0') {
            dash_copy_str(out->buttons[out->nbuttons++], sizeof(out->buttons[0]), b);
        }
    }
    const cJSON *more = cJSON_GetObjectItemCaseSensitive(root, "more");
    out->more = cJSON_IsNumber(more) && more->valueint > 0 ? more->valueint : 0;
    const cJSON *m = cJSON_GetObjectItemCaseSensitive(root, "manager");
    if (cJSON_IsString(m) && (strncmp(m->valuestring, "http://", 7) == 0) &&
        strlen(m->valuestring) < sizeof(out->manager)) {
        strcpy(out->manager, m->valuestring);
        size_t n = strlen(out->manager);
        while (n > 0 && out->manager[n - 1] == '/') {
            out->manager[--n] = '\0';
        }
    }
    return 0;
}
