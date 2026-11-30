#include "app.h"
#include <stdio.h>
#include <string.h>

#include "app_context.h"
#include "app_config.h"

#include "esp_err.h"
#include "esp_log.h"
#include "esp_event.h"

#include "app_touch_multi.h"
#include "actions.h"

#include "esp_board_manager.h"
#include "board_battery.h"
#include "network_manager.h"
#include "ota_manager.h"

#include "ui.h"

#include "esp_lvgl_port.h"
#include "esp_lvgl_port_disp.h"
#include "esp_lcd_mipi_dsi.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"

#include "dev_display_lcd.h"
#include "dev_lcd_touch.h"

#include "esp_heap_caps.h"

static const char *TAG = "APP";
static const char *CRITICAL_ERROR_ACTION_REQUIRED =
    "Please restart the device. "
    "If the problem persists, contact technical support.";

static app_context_t app_context;
static esp_err_t app_lvgl_deinit(app_context_t *ctx);

static esp_err_t app_before_update(void *user_ctx)
{
    esp_err_t err;
    app_context_t *app_ctx = (app_context_t *)user_ctx;

    ESP_LOGW(TAG, "OTA: Application pre-flash callback");

    /* Deinit performs STOP internally, then tears down Wi-Fi and ESP-Hosted. */
    err = network_manager_deinit(app_ctx->network);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Network Manager deinit failed: %s",
                 esp_err_to_name(err));
        return err;
    }

    ESP_LOGI(TAG, "Network Manager and ESP-Hosted deinitialized");

    /* Deinitialize Battery */
    err = board_battery_deinit(app_ctx->battery);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Battery deinit failed: %s",
                 esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(TAG, "Battery deinitialized");

    /* LVGL can be deinitialized only after all media tasks have exited. */
    err = app_lvgl_deinit(app_ctx);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "LVGL deinit failed: %s",
                 esp_err_to_name(err));
        return err;
    }

    err = esp_board_manager_deinit();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Board Manager deinit failed: %s",
                 esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(TAG, "Board Manager deinitialized");
    return ESP_OK;
}

static void app_update_available(
    const ota_firmware_info_t *info,
    void *user_ctx)
{
    (void)user_ctx;

    ESP_LOGW(TAG, "OTA: Update available");
    ESP_LOGI(TAG, "  Version: %s", info->version);
    ESP_LOGI(TAG, "  Description: %s",
             info->description[0] != '\0' ? info->description : "(none)");
    ESP_LOGI(TAG, "  Release date: %s",
             info->release_date[0] != '\0' ? info->release_date : "(none)");
    ESP_LOGI(TAG, "  Size: %u bytes", (unsigned)info->size);
}

// static void show_settings_event(lv_event_t *event)
// {
//     lv_obj_add_flag(objects.home, LV_OBJ_FLAG_HIDDEN);
//     lv_obj_remove_flag(objects.setting, LV_OBJ_FLAG_HIDDEN);
// }

// static void show_home_event(lv_event_t *event)
// {
//     lv_obj_add_flag(objects.setting, LV_OBJ_FLAG_HIDDEN);
//     lv_obj_remove_flag(objects.home, LV_OBJ_FLAG_HIDDEN);
// }

static esp_err_t unregister_dsi_callbacks(app_context_t *ctx)
{
    esp_err_t err;

    if (ctx->panel == NULL) {
        return ESP_OK;
    }

    const esp_lcd_dpi_panel_event_callbacks_t empty_callbacks = {0};

    err = esp_lcd_dpi_panel_register_event_callbacks(
        ctx->panel, &empty_callbacks, NULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to unregister DSI callbacks: %s",
                 esp_err_to_name(err));
        return err;
    }

    ESP_LOGI(TAG, "DSI callbacks unregistered");
    return ESP_OK;
}

static esp_err_t app_remove_touch_multi(void)
{
    esp_err_t err;
    err = app_touch_multi_remove();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to remove multi-touch: %s",
            esp_err_to_name(err));
        return err;
    }

    ESP_LOGI(TAG, "Multi-touch removed");
    return ESP_OK;
}

static esp_err_t app_remove_disp(app_context_t *ctx)
{
    esp_err_t err;

    if (ctx->display == NULL) {
        return ESP_OK;
    }

    err = lvgl_port_remove_disp(ctx->display);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to remove display: %s",
            esp_err_to_name(err));
        return err;
    }
    ctx->display = NULL;
    ctx->panel = NULL;

    ESP_LOGI(TAG, "Display removed");
    return ESP_OK;
}

static esp_err_t app_lvgl_init(app_context_t *ctx)
{
    esp_err_t err;

    /* Get LCD handles created by Board Manager */
    dev_display_lcd_handles_t *lcd = NULL;

    err = esp_board_manager_get_device_handle(
            "display_lcd",
            (void **)&lcd);
    if(err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to get LCD handles: %s",
                 esp_err_to_name(err));
        return err;
    }

    if (lcd == NULL ||
        lcd->panel_handle == NULL ||
        lcd->io_handle == NULL) {
        ESP_LOGE(TAG, "Invalid LCD handles");
        return ESP_ERR_INVALID_STATE;
    }

    ESP_LOGI(TAG, "LCD handles retrieved successfully");
    ESP_LOGI(TAG, "LCD panel: %p", lcd->panel_handle);
    ESP_LOGI(TAG, "LCD IO: %p", lcd->io_handle);

    dev_display_lcd_config_t *lcd_cfg = NULL;

    err = esp_board_manager_get_device_config(
        "display_lcd",
        (void **)&lcd_cfg
    );

    if (err != ESP_OK || lcd_cfg == NULL) {
        ESP_LOGE(TAG, "Failed to get LCD config: %s",
                esp_err_to_name(err));
        return err != ESP_OK ? err : ESP_ERR_INVALID_STATE;
    }

    ESP_LOGI(TAG, "LCD resolution: %lu x %lu",
            (unsigned long)lcd_cfg->lcd_width,
            (unsigned long)lcd_cfg->lcd_height);

    ESP_LOGI(TAG, "LCD frame format: %d", lcd_cfg->frame_format);
    ESP_LOGI(TAG, "LCD subtype: %s", lcd_cfg->sub_type);

    /* Initialize LVGL port */
    lvgl_port_cfg_t lvgl_cfg = ESP_LVGL_PORT_INIT_CONFIG();
    lvgl_cfg.task_affinity = 0;
    lvgl_cfg.task_priority = 5;
    err = lvgl_port_init(&lvgl_cfg);
    if(err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to initialize LVGL port: %s",
                 esp_err_to_name(err));
        return err;
    }

    /* Configure LVGL display */
    const lvgl_port_display_cfg_t disp_cfg = {
        .io_handle = lcd->io_handle,
        .panel_handle = lcd->panel_handle,
        .control_handle = NULL,

        .buffer_size = lcd_cfg->lcd_width * lcd_cfg->lcd_height,
        .double_buffer = true,

        .hres = lcd_cfg->lcd_width,
        .vres = lcd_cfg->lcd_height,

        .monochrome = false,

        .rotation = {
            .swap_xy = lcd_cfg->swap_xy,
            .mirror_x = lcd_cfg->mirror_x,
            .mirror_y = lcd_cfg->mirror_y,
        },

        .color_format = LV_COLOR_FORMAT_RGB888,

        .flags = {
            .buff_spiram = true,
            .buff_dma = false,
            .sw_rotate = false,
            .full_refresh = false,
            .direct_mode = true,
        },
    };
    const lvgl_port_display_dsi_cfg_t dsi_cfg = {
        .flags = {
            .avoid_tearing = true,
        },
    };

    /*
     * Lock LVGL before adding the display.
     * This prevents the LVGL task from rendering
     * the first frame before the background is set.
     */
    if (!lvgl_port_lock(0)) {
        ESP_LOGE(TAG, "Failed to lock LVGL");
        lvgl_port_stop();
        lvgl_port_deinit();
        return ESP_FAIL;
    }
    
    ctx->display = lvgl_port_add_disp_dsi(&disp_cfg, &dsi_cfg);
    ctx->panel = lcd->panel_handle;
    if (ctx->display == NULL) {
        ESP_LOGE(TAG, "Failed to add LVGL DSI display");
        lvgl_port_unlock();
        lvgl_port_stop();
        lvgl_port_deinit();
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "LVGL display initialized successfully");

    /* Get Touch device handle from Board Manager */
    dev_lcd_touch_handles_t *touch = NULL;
    err = esp_board_manager_get_device_handle(
        "lcd_touch",
        (void **)&touch
    );
    if (err != ESP_OK || touch == NULL ||
        touch->touch_handle == NULL) {
        ESP_LOGE(TAG, "Failed to get Touch handle: %s",
                esp_err_to_name(err != ESP_OK
                    ? err : ESP_ERR_INVALID_STATE));

        esp_err_t cleanup_err = unregister_dsi_callbacks(ctx);
        if (cleanup_err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to unregister DSI callbacks: %s",
                    esp_err_to_name(cleanup_err));
        }
        cleanup_err = app_remove_disp(ctx);
        if (cleanup_err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to remove display: %s",
                     esp_err_to_name(cleanup_err));
        }
        lvgl_port_unlock();
        lvgl_port_stop();
        lvgl_port_deinit();
        return err != ESP_OK? err : ESP_ERR_INVALID_STATE;
    }

    /* Register GT911 as five independent LVGL pointer devices */
    err = app_touch_multi_add(ctx->display, touch->touch_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to add five-point LVGL Touch: %s",
                 esp_err_to_name(err));
        esp_err_t cleanup_err = unregister_dsi_callbacks(ctx);
        if (cleanup_err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to unregister DSI callbacks: %s",
                    esp_err_to_name(cleanup_err));
        }
        cleanup_err = app_remove_disp(ctx);
        if (cleanup_err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to remove display: %s",
                     esp_err_to_name(cleanup_err));
        }
        lvgl_port_unlock();
        lvgl_port_stop();
        lvgl_port_deinit();
        return err;
    }
    ESP_LOGI(TAG, "Five-point LVGL Touch initialized successfully");

    // /* Set initial screen background before first refresh */
    // lv_obj_t *screen = lv_display_get_screen_active(ctx->display);

    // lv_obj_set_style_bg_color(
    //     screen,
    //     lv_color_hex(0x000000),
    //     LV_PART_MAIN
    // );

    // lv_obj_set_style_bg_opa(
    //     screen,
    //     LV_OPA_COVER,
    //     LV_PART_MAIN
    // );

    // /* Initialize EEZ UI */
    ui_init();
    ctx->current_screen = _SCREEN_ID_FIRST;
    // 3. Initialize App Actions
    err = app_actions_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "App Actions init failed: %s",
             esp_err_to_name(err));
        esp_err_t cleanup_err = unregister_dsi_callbacks(ctx);
        if (cleanup_err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to unregister DSI callbacks: %s",
                    esp_err_to_name(cleanup_err));
        }
        cleanup_err = app_remove_disp(ctx);
        if (cleanup_err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to remove display: %s",
                    esp_err_to_name(cleanup_err));
        }
        lvgl_port_unlock();
        lvgl_port_stop();
        lvgl_port_deinit();
        return err;
    }

    /* Allow LVGL task to start rendering */
    lvgl_port_unlock();
    ESP_LOGI(TAG, "Application initialized");

    ctx->ui_ready = true;
    return ESP_OK;
}

static esp_err_t app_lvgl_deinit(app_context_t *ctx)
{
    esp_err_t err;

    ESP_LOGI(TAG, "Deinitializing LVGL...");

    if (!lvgl_port_lock(0)) {
        ESP_LOGE(TAG, "Failed to lock LVGL");
        return ESP_FAIL;
    }

    /* Unregister DSI panel callbacks */
    err = unregister_dsi_callbacks(ctx);
    if (err != ESP_OK) {
        lvgl_port_unlock();
        ESP_LOGE(TAG, "Failed to unregister DSI callbacks: %s",
                 esp_err_to_name(err));
        return err;
    }

    /* Remove all five LVGL touch pointers */
    err = app_remove_touch_multi();
    if (err != ESP_OK) {
        lvgl_port_unlock();
        ESP_LOGE(TAG, "Failed to remove multi-touch: %s",
                 esp_err_to_name(err));
        return err;
    }

    err = app_remove_disp(ctx);
    if (err != ESP_OK) {
        lvgl_port_unlock();
        ESP_LOGE(TAG, "Failed to remove display: %s",
                 esp_err_to_name(err));
        return err;
    }

    lvgl_port_unlock();

    /* Stop LVGL timer */
    err = lvgl_port_stop();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to stop LVGL timer: %s",
                 esp_err_to_name(err));
        return err;
    }

    /* Stop LVGL task and deinitialize LVGL */
    err = lvgl_port_deinit();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "LVGL port deinit failed: %s",
                 esp_err_to_name(err));
        return err;
    }

    ESP_LOGI(TAG, "LVGL deinitialized");

    return ESP_OK;
}

static void app_update_startup_progress(app_context_t *ctx,
                                        app_component_id_t component_id)
{
    int progress = 0;
    const char *message = "Initializing components...";

    if (ctx->battery_status.ready) {
        progress += 50;
    }
    if (ctx->network_status.ready) {
        progress += 30;
    }
    if (ctx->ota_status.ready) {
        progress += 20;
    }

    switch (component_id) {
        case APP_COMPONENT_BATTERY:
            message = ctx->battery_status.message;
            break;
        case APP_COMPONENT_NETWORK:
            message = ctx->network_status.message;
            break;
        case APP_COMPONENT_OTA:
            message = ctx->ota_status.message;
            break;
        default:
            break;
    }

    init_screen_update_progress(progress, message);
}

static void app_battery_event_handler(
    void *arg,
    esp_event_base_t event_base,
    int32_t event_id,
    void *event_data)
{
    app_context_t *ctx = (app_context_t *)arg;

    if (event_data == NULL) {
        return;
    }

    const board_battery_event_data_t *data =
        (const board_battery_event_data_t *)event_data;

    switch (event_id) {
        case BOARD_BATTERY_EVENT_READY:
            ESP_LOGI(TAG, "Battery ready: %.1f%%",
                    data->percentage);
            app_request_t request = {
                .type = APP_REQUEST_COMPONENT_READY,
                .data.component_ready.component_id = APP_COMPONENT_BATTERY
            };

            if (xQueueSend(ctx->queue, &request, portMAX_DELAY) != pdTRUE) {
                ESP_LOGE(TAG, "Failed to send Battery Ready Request");
            }
            break;
        case BOARD_BATTERY_EVENT_DATA_UPDATED:
            /* Battery data updated */
            break;
        case BOARD_BATTERY_EVENT_CHARGING_CHANGED:
            if (data->is_charging) {
                ESP_LOGI(TAG, "Battery charging started");
            } else {
                ESP_LOGI(TAG, "Battery charging stopped");
            }
            break;
        case BOARD_BATTERY_EVENT_INIT_FAILED:
            ESP_LOGE(TAG, "Battery initialization failed");
            break;
        default:
            break;
    }
}

static void app_network_event_handler(
    void *arg,
    esp_event_base_t event_base,
    int32_t event_id,
    void *event_data)
{
    app_context_t *ctx = (app_context_t *)arg;
    if (ctx == NULL) {
        return;
    }
    switch (event_id) {
        case NETWORK_EVENT_STARTED:
            app_request_t request = {
                .type = APP_REQUEST_COMPONENT_READY,
                .data.component_ready = {
                    .component_id = APP_COMPONENT_NETWORK
                }
            };
            if (xQueueSend(ctx->queue, &request, portMAX_DELAY) != pdTRUE) {
                ESP_LOGE(TAG, "Failed to send Network Ready Request");
            }
            break;
        case NETWORK_EVENT_STOPPED:
            break;
        case NETWORK_EVENT_CONNECT_FAILED:
            break;
        default:
            break;
    }
}

static void app_ota_event_handler(
    void *arg,
    esp_event_base_t event_base,
    int32_t event_id,
    void *event_data)
{
    app_context_t *ctx = (app_context_t *)arg;
    if (ctx == NULL) {
        return;
    }
    switch (event_id) {
        case OTA_MANAGER_EVENT_READY:
            app_request_t request = {
                .type = APP_REQUEST_COMPONENT_READY,
                .data.component_ready = {
                    .component_id = APP_COMPONENT_OTA
                }
            };
            if (xQueueSend(ctx->queue, &request, portMAX_DELAY) != pdTRUE) {
                ESP_LOGE(TAG, "Failed to send OTA Ready Request");
            }
            break;  
        default:
            break;
    }
}

static esp_err_t app_startup(app_context_t *ctx)
{
    esp_err_t err = app_lvgl_init(ctx);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "LVGL init failed: %s",
                esp_err_to_name(err));
        ctx->error = (app_error_info_t) {
            .level = APP_ERROR_LEVEL_NONE,
            .component = "LVGL",
            .message = "LVGL initialization failed",
            .error_code = err,
            .action_required = CRITICAL_ERROR_ACTION_REQUIRED
        };
        return err;
    }

    err = esp_event_handler_register(
        BOARD_BATTERY_EVENT,
        ESP_EVENT_ANY_ID,
        app_battery_event_handler,
        ctx
    );
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to register event handler for %s",
            esp_err_to_name(err));
        ctx->error = (app_error_info_t) {
            .level = APP_ERROR_LEVEL_CRITICAL,
            .component = "Battery",
            .message = "Failed to register battery event handler",
            .error_code = err,
            .action_required = CRITICAL_ERROR_ACTION_REQUIRED
        };
        return err;
    }

    err = board_battery_init(&ctx->battery);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Battery init failed: %s",
                esp_err_to_name(err));
        ctx->error = (app_error_info_t) {
            .level = APP_ERROR_LEVEL_CRITICAL,
            .component = "board_battery",
            .message = "Failed to initialize battery",
            .error_code = err,
            .action_required = CRITICAL_ERROR_ACTION_REQUIRED
        };
        return err;
    }

    err = network_manager_init(&ctx->network);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Network Manager init failed: %s",
                esp_err_to_name(err));
        ctx->error = (app_error_info_t) {
            .level = APP_ERROR_LEVEL_CRITICAL,
            .component = "network_manager",
            .message = "Failed to initialize Network",
            .error_code = err,
            .action_required = CRITICAL_ERROR_ACTION_REQUIRED
        };
        return err;
    }
    ESP_LOGI(TAG, "Network Manager initialized");   

     err = esp_event_handler_register(
        NETWORK_MANAGER_EVENT,
        ESP_EVENT_ANY_ID,
        app_network_event_handler,
        ctx
    );
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to register event handler for %s",
            esp_err_to_name(err));
        ctx->error = (app_error_info_t) {
            .level = APP_ERROR_LEVEL_CRITICAL,
            .component = "Network",
            .message = "Failed to register network event handler",
            .error_code = err,
            .action_required = CRITICAL_ERROR_ACTION_REQUIRED
        };
        return err;
    }

    err = network_manager_start(ctx->network);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Network Manager start failed: %s",
                esp_err_to_name(err));
        ctx->error = (app_error_info_t) {
            .level = APP_ERROR_LEVEL_CRITICAL,
            .component = "network_manager",
            .message = "Failed to start Network Manager",
            .error_code = err,
            .action_required = CRITICAL_ERROR_ACTION_REQUIRED
        };
        return err;
    }     

    err = esp_event_handler_register(
        OTA_MANAGER_EVENT,
        ESP_EVENT_ANY_ID,
        app_ota_event_handler,
        ctx
    );
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to register event handler for %s",
            esp_err_to_name(err));
        ctx->error = (app_error_info_t) {
            .level = APP_ERROR_LEVEL_CRITICAL,
            .component = "OTA",
            .message = "Failed to register OTA event handler",
            .error_code = err,
            .action_required = CRITICAL_ERROR_ACTION_REQUIRED
        };
        return err;
    }

    ota_manager_config_t ota_config = APP_OTA_CONFIG;
    ota_config.network = ctx->network;
    ota_config.user_ctx = ctx;
    err = ota_manager_init(
        &ctx->ota,
        &ota_config
    );
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "OTA Manager init failed: %s",
                esp_err_to_name(err));
        ctx->error = (app_error_info_t) {
            .level = APP_ERROR_LEVEL_CRITICAL,
            .component = "ota_manager",
            .message = "Failed to initialize OTA",
            .error_code = err,
            .action_required = CRITICAL_ERROR_ACTION_REQUIRED
        };
        return err;
    }
    ESP_LOGI(TAG, "OTA Manager initialized");

    return ESP_OK;
}

static esp_err_t app_process_request(
    app_context_t *ctx,
    const app_request_t *request)
{
    switch (request->type)
    {
    case APP_REQUEST_STARTUP:
        {        
            esp_err_t err = app_startup(ctx);
            if(err!=ESP_OK){
                return err;
            }
        }
        break;
    case APP_REQUEST_COMPONENT_READY:
        switch (request->data.component_ready.component_id) {
            case APP_COMPONENT_BATTERY:
                ctx->battery_status.ready = true;
                ctx->battery_status.message = "Battery ready";
                break;
            case APP_COMPONENT_NETWORK:
                ctx->network_status.ready = true;
                ctx->network_status.message = "Network Manager started";
                break;
            case APP_COMPONENT_OTA:
                ctx->ota_status.ready = true;
                ctx->ota_status.message = "OTA ready";
                break;
            default:
                ESP_LOGW(TAG, "Unknown component ID");
                break;
        }
        if( ctx->network_status.ready &&
            ctx->battery_status.ready &&
            ctx->ota_status.ready)
        {
            if(!ctx->firmware_confirmed){
                esp_err_t err = ota_manager_confirm_running_firmware();
                if (err != ESP_OK) {
                    ESP_LOGE(TAG, "Firmware confirmation failed: %s",
                            esp_err_to_name(err));
                    ctx->error = (app_error_info_t) {
                        .level = APP_ERROR_LEVEL_CRITICAL,
                        .component = "OTA_mameger",
                        .error_code = err,
                        .message = "Firmware confirmation failed",
                        .action_required = CRITICAL_ERROR_ACTION_REQUIRED
                    };
                    return err;
                }
                ctx->firmware_confirmed = true;
            }
            app_request_t request = {
                .type = APP_REQUEST_SHOW_SCREEN,
                .data.show_screen.screen_id = SCREEN_ID_MAIN
            };
            if (xQueueSend(ctx->queue, &request, portMAX_DELAY) != pdTRUE) {
                ESP_LOGE(TAG, "Failed to send Show Screen Request");
            }
        }
        app_update_startup_progress(ctx, 
            request->data.component_ready.component_id);
        break;
    case APP_REQUEST_COMPONENT_ERROR:
        break;
    case APP_REQUEST_SHOW_SCREEN:
        switch (request->data.show_screen.screen_id)
        {
            case SCREEN_ID_MAIN:
                {
                    app_action_show_screen(ctx, SCREEN_ID_MAIN);
                }
                break;
            case SCREEN_ID_SCREEN_CRITICAL_ERROR:
                {
                    app_error_info_t *error = 
                        (app_error_info_t *)request->data.show_screen.data;                                 
                    app_action_show_screen(ctx, SCREEN_ID_SCREEN_CRITICAL_ERROR);
                    screen_critical_update_error(error);
                }
                break;
            default:
                break;
        }
        break;
    case APP_REQUEST_SHUTDOWN:
        break;
    default:
        {
            ESP_LOGW(TAG, "Unknown App Request: %d", request->type);
            ctx->error = (app_error_info_t) {
                .level = APP_ERROR_LEVEL_WARNING,
                .message = "Unknown App Request"
            };
            return ESP_ERR_INVALID_ARG;
        }
    }
    return ESP_OK;
}

static void esp_log_error(app_error_info_t *error)
{
    if (error == NULL) {
        ESP_LOGE(TAG, "Error information is NULL");
        return;
    }
    switch (error->level){
        case APP_ERROR_LEVEL_CRITICAL:
            ESP_LOGE(TAG, "Application entered critical state");
            break;
        case APP_ERROR_LEVEL_ERROR:
            ESP_LOGE(TAG, "Application error");
            break;
        case APP_ERROR_LEVEL_WARNING:
            ESP_LOGW(TAG, "Application warning");
            break;
        case APP_ERROR_LEVEL_NONE:
            ESP_LOGE(TAG, "Application log");
            break;
        default:
            ESP_LOGE(TAG, "Unknown error level");
            break;
    }
    ESP_LOGE(TAG, "Component: %s",
             error->component ? error->component : "Unknown");
    ESP_LOGE(TAG, "Message: %s",
             error->message ? error->message : "Unknown");
    ESP_LOGE(TAG, "Error: %s",
             esp_err_to_name(error->error_code));
    ESP_LOGE(TAG, "Action required: %s",
             error->action_required ? error->action_required : "Unknown");
}

static void app_main_task(void *arg)
{
    app_context_t *ctx = (app_context_t *)arg;
    app_request_t request;

    for(;;){
        if (xQueueReceive(ctx->queue, &request, portMAX_DELAY) == pdTRUE) {
            if (ctx->error.level == APP_ERROR_LEVEL_CRITICAL) {
                switch (request.type) {
                case APP_REQUEST_RECOVERY:
                case APP_REQUEST_RESTART:
                case APP_REQUEST_SHOW_SCREEN:
                    break;
                default:
                    continue;
                }
            }

            esp_err_t err = app_process_request(ctx, &request);
            if(err != ESP_OK){
                esp_log_error(&ctx->error);

                if (ctx->error.level == APP_ERROR_LEVEL_CRITICAL) {
                    if (ctx->ui_ready) {
                        if(ctx->current_screen!=SCREEN_ID_SCREEN_CRITICAL_ERROR){
                            ESP_LOGW(TAG, "send request screen critical.");
                            app_request_t request = {
                                .type = APP_REQUEST_SHOW_SCREEN,
                                .data.show_screen.screen_id = SCREEN_ID_SCREEN_CRITICAL_ERROR,
                                .data.show_screen.data = &ctx->error
                            };
                            if (xQueueSend(ctx->queue, &request, portMAX_DELAY) != pdTRUE) {
                                ESP_LOGE(TAG, "Failed to send Show Screen Request");
                            }
                        }
                    }
                }
                continue;
            }
        }
    }
}

esp_err_t app_init(void)
{
    memset(&app_context, 0, sizeof(app_context));

    app_context.error = (app_error_info_t) {
        .component = NULL,
        .message = NULL,
        .error_code = ESP_FAIL,
        .action_required = NULL,
        .level = APP_ERROR_LEVEL_NONE
    };
    app_context.queue = xQueueCreateStatic(
        APP_QUEUE_LENGTH,
        sizeof(app_request_t),
        app_context.queue_storage,
        &app_context.queue_buffer
    );
    if (app_context.queue == NULL) {
        ESP_LOGE(TAG, "Failed to create App Queue");
        return ESP_ERR_NO_MEM;
    }

    app_context.task = xTaskCreateStatic(
        app_main_task,
        "app_task",
        APP_TASK_STACK_DEPTH,
        &app_context,
        APP_TASK_PRIORITY,
        app_context.task_stack,
        &app_context.task_buffer
    );
    if (app_context.task == NULL) {
        ESP_LOGE(TAG, "Failed to create App Task");
        return ESP_ERR_NO_MEM;
    }
    /* Send Startup Request */
    app_request_t request = {
        .type = APP_REQUEST_STARTUP
    };

    if (xQueueSend(app_context.queue, &request, 0) != pdTRUE) {
        ESP_LOGE(TAG, "Failed to send App Startup Request");
        return ESP_FAIL;
    }
    return ESP_OK;
}