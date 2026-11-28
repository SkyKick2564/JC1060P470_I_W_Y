#ifndef SCREEN_CRITICAL_ACTION_H
#define SCREEN_CRITICAL_ACTION_H

#include "esp_err.h"

typedef struct {
    const char *component;
    const char *message;
    esp_err_t error_code;
    const char *action_required;
} app_error_info_t;

esp_err_t screen_critical_action_init(void);
void screen_critical_update_error(app_error_info_t *error);

#endif