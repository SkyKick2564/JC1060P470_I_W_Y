#include "screen_critical_action.h"

#include <stddef.h>
#include <stdio.h>

#include "esp_err.h"

#include "lvgl.h"
#include "ui.h"
#include "esp_lvgl_port.h"

esp_err_t screen_critical_action_init(void)
{
    if(objects.txt_component == NULL ||
        objects.txt_error_description == NULL ||
        objects.txt_error_code == NULL ||
        objects.txt_action_required == NULL)
    {
        return ESP_ERR_INVALID_STATE;
    }
    return ESP_OK;
}

void screen_critical_update_error(app_error_info_t *error)
{
    char error_code[64];

    if (error == NULL) {
        return;
    }

    if (!lvgl_port_lock(0)) {
        return;
    }

    lv_label_set_text(
        objects.txt_component,
        error->component ? error->component : ""
    );
    lv_label_set_text(
        objects.txt_error_description,
        error->message ? error->message : ""
    );

    snprintf(
        error_code,
        sizeof(error_code),
        "%s (%d)",
        esp_err_to_name(error->error_code),
        (int)error->error_code
    );
    lv_label_set_text(objects.txt_error_code, error_code);

    lv_label_set_text(
        objects.txt_action_required,
        error->action_required ? error->action_required : ""
    );

    // // Switch to Critical Update Screen
    // if (lv_screen_active() != objects.screen_critical_error) {
    //     lv_screen_load(objects.screen_critical_error);
    // }

    lvgl_port_unlock();
}