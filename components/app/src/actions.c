#include "actions.h"
#include "lvgl.h"
#include "ui.h"
#include "esp_lvgl_port.h"

#include "app_context.h"

#include "init_screen_actions.h"
#include "home_actions.h"
#include "control_center_actions.h"
#include "screen_critical_action.h"

esp_err_t app_actions_init(void)
{
    esp_err_t err = init_screen_actions_init();
    if (err != ESP_OK) {
        return err;
    }

    err = screen_critical_action_init();
    if(err != ESP_OK){
        return err;
    }

    err = home_actions_init();
    if (err != ESP_OK) {
        return err;
    }

    return control_center_actions_init();
}

void app_action_show_screen(
    app_context_t *ctx,
    enum ScreensEnum screenId)
{
    if (!lvgl_port_lock(0)) {
        return;
    }

    loadScreen(screenId);
    ctx->current_screen = screenId;

    lvgl_port_unlock();
}
