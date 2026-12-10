#pragma once
void page_browse_reload(void);
void page_home_changed(void);
#include "app/alert_msg.h"
void page_home_alert_show(const alert_t *a);
void page_home_alert_clear(void);
const char *page_home_alert_id(void);
void page_control_home_after_changed(void);
