#ifndef SCREEN_CRITICAL_ACTION_H
#define SCREEN_CRITICAL_ACTION_H

#include "esp_err.h"
#include "app_context.h"

esp_err_t screen_critical_action_init(void);
void screen_critical_update_error(app_error_info_t *error);

#endif