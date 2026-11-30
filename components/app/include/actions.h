#ifndef ACTIONS_H
#define ACTIONS_H

#include "esp_err.h"

#include "ui.h"
#include "init_screen_actions.h"
#include "home_actions.h"
#include "control_center_actions.h"
#include "screen_critical_action.h"

esp_err_t app_actions_init(void);
void app_action_show_screen(
    app_context_t *ctx,
    enum ScreensEnum screenId);

#endif
