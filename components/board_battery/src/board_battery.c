#include "board_battery.h"
#include "board_battery_private.h"

#include <limits.h>

#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_event.h"

#include "esp_board_manager.h"

#include "periph_adc.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

static const char *TAG = "board_battery";

ESP_EVENT_DEFINE_BASE(BOARD_BATTERY_EVENT);

static void board_battery_task(void *arg);

static esp_err_t battery_read_voltage(
    board_battery_context_t *ctx,
    int *voltage_mv
)
{
    if (ctx == NULL || voltage_mv == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (ctx->adc_periph == NULL ||
        ctx->adc_periph->oneshot == NULL ||
        ctx->adc_config == NULL ||
        ctx->adc_cali_handle == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    int raw_samples[BOARD_BATTERY_ADC_OVERSAMPLE_COUNT];
    int raw_min = INT_MAX;
    int raw_max = 0;
    int adc_voltage_mv = 0;

    /*
     * The external divider is 68k / 100k with 10nF across the
     * lower resistor. Its Thevenin resistance is about 40.5k and
     * the RC time constant is about 0.405ms.
     *
     * Allow the node to settle before sampling. Then use a trimmed
     * mean of raw ADC codes: averaging reduces conversion noise and
     * trimming rejects occasional outliers. Calibrate only after
     * averaging so the integer-mV calibration output does not discard
     * sub-mV information from individual conversions.
     */
    vTaskDelay(pdMS_TO_TICKS(BOARD_BATTERY_ADC_SETTLE_DELAY_MS));

    for (int i = 0; i < BOARD_BATTERY_ADC_OVERSAMPLE_COUNT; i++) {
        esp_err_t err = adc_oneshot_read(
            ctx->adc_periph->oneshot,
            ctx->adc_config->cfg.oneshot.channel_id,
            &raw_samples[i]
        );
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "ADC read failed: %s", esp_err_to_name(err));
            return err;
        }

        if (raw_samples[i] < raw_min) {
            raw_min = raw_samples[i];
        }
        if (raw_samples[i] > raw_max) {
            raw_max = raw_samples[i];
        }

        if (i + 1 < BOARD_BATTERY_ADC_OVERSAMPLE_COUNT) {
            vTaskDelay(pdMS_TO_TICKS(BOARD_BATTERY_ADC_OVERSAMPLE_DELAY_MS));
        }
    }

    /* Sort raw samples before removing the highest and lowest outliers. */
    for (int i = 0; i < BOARD_BATTERY_ADC_OVERSAMPLE_COUNT - 1; i++) {
        for (int j = i + 1; j < BOARD_BATTERY_ADC_OVERSAMPLE_COUNT; j++) {
            if (raw_samples[i] > raw_samples[j]) {
                int temp = raw_samples[i];
                raw_samples[i] = raw_samples[j];
                raw_samples[j] = temp;
            }
        }
    }

    int64_t raw_sum = 0;
    const int first = BOARD_BATTERY_ADC_TRIM_COUNT;
    const int last = BOARD_BATTERY_ADC_OVERSAMPLE_COUNT -
                     BOARD_BATTERY_ADC_TRIM_COUNT;
    for (int i = first; i < last; i++) {
        raw_sum += raw_samples[i];
    }

    const int averaged_raw = (int)(
        (raw_sum + (last - first) / 2) / (last - first)
    );

    /* Convert the averaged ADC raw code to calibrated voltage (mV). */
    esp_err_t err = adc_cali_raw_to_voltage(
        ctx->adc_cali_handle,
        averaged_raw,
        &adc_voltage_mv
    );
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ADC calibration failed: %s", esp_err_to_name(err));
        return err;
    }

    ESP_LOGD(TAG,
             "ADC raw: avg=%d min=%d max=%d, calibrated=%d mV",
             averaged_raw, raw_min, raw_max, adc_voltage_mv);

    /*
     * Reconstruct battery voltage from the actual divider topology:
     * VBAT -- R1(68k) -- ADC node -- R2(100k) -- GND.
     * The 10nF capacitor is parallel to R2 and provides analog low-pass
     * filtering; it does not change the DC divider ratio.
     */
    *voltage_mv = (int)(
        ((int64_t)adc_voltage_mv *
         (BOARD_BATTERY_DIVIDER_R1_OHM + BOARD_BATTERY_DIVIDER_R2_OHM) +
         BOARD_BATTERY_DIVIDER_R2_OHM / 2) /
        BOARD_BATTERY_DIVIDER_R2_OHM
    );
    return ESP_OK;
}

static esp_err_t battery_voltage_filter(
    board_battery_context_t *ctx,
    int voltage_mv,
    int *filtered_voltage_mv
)
{
    if (ctx == NULL || filtered_voltage_mv == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    ctx->voltage_samples[ctx->voltage_sample_index] = voltage_mv;

    ctx->voltage_sample_index = 
        (ctx->voltage_sample_index + 1) % 
        BOARD_BATTERY_VOLTAGE_FILTER_SAMPLES;
    
    if (ctx->voltage_sample_count < BOARD_BATTERY_VOLTAGE_FILTER_SAMPLES) {
        ctx->voltage_sample_count++;
    }

    /* Warm-up: wait until all 9 samples are available */
    if (ctx->voltage_sample_count < BOARD_BATTERY_VOLTAGE_FILTER_SAMPLES) {
        return ESP_ERR_NOT_FINISHED;
    }

    /* Copy samples for sorting */
    int sorted[BOARD_BATTERY_VOLTAGE_FILTER_SAMPLES];
    for (int i = 0; i < BOARD_BATTERY_VOLTAGE_FILTER_SAMPLES; i++) {
        sorted[i] = ctx->voltage_samples[i];
    }
    for (int i = 0; i < BOARD_BATTERY_VOLTAGE_FILTER_SAMPLES - 1; i++) {
        for (int j = i + 1; j < BOARD_BATTERY_VOLTAGE_FILTER_SAMPLES; j++) {
            if (sorted[i] > sorted[j]) {
                int temp = sorted[i];
                sorted[i] = sorted[j];
                sorted[j] = temp;
            }
        }
    }

    /* Calculate Median */
    int median_mv = sorted[BOARD_BATTERY_VOLTAGE_FILTER_SAMPLES / 2];

    /* Initialize EMA after warm-up */
    if (!ctx->voltage_ema_initialized) {
        ctx->voltage_ema = (float)median_mv;
        ctx->voltage_ema_initialized = true;
    } else {
        /* Apply EMA Low-pass Filter */
        ctx->voltage_ema =
            (BOARD_BATTERY_VOLTAGE_EMA_ALPHA * (float)median_mv) +
            ((1.0f - BOARD_BATTERY_VOLTAGE_EMA_ALPHA) * ctx->voltage_ema);
    }

    *filtered_voltage_mv = (int)(ctx->voltage_ema + 0.5f);

    return ESP_OK;
}


static float battery_voltage_to_percentage(int voltage_mv)
{
    typedef struct {
        int voltage_mv;
        float percentage;
    } battery_level_t;

    /*
     * Rescaled from the original 3000-4200mV curve so this battery
     * system reports full charge at 4120mV, while preserving the
     * original percentage distribution across the voltage range.
     */
    static const battery_level_t levels[] = {
        {4120, 100.0f},
        {4073,  95.0f},
        {4036,  90.0f},
        {4008,  85.0f},
        {3952,  80.0f},
        {3915,  75.0f},
        {3887,  70.0f},
        {3849,  65.0f},
        {3812,  60.0f},
        {3793,  55.0f},
        {3765,  50.0f},
        {3737,  45.0f},
        {3719,  40.0f},
        {3691,  35.0f},
        {3653,  30.0f},
        {3616,  25.0f},
        {3569,  20.0f},
        {3513,  15.0f},
        {3448,  10.0f},
        {3373,   5.0f},
        {3000,   0.0f},
    };

    const int count = sizeof(levels) / sizeof(levels[0]);

    if (voltage_mv >= levels[0].voltage_mv) {
        return 100.0f;
    }

    if (voltage_mv <= levels[count - 1].voltage_mv) {
        return 0.0f;
    }

    for (int i = 0; i < count - 1; i++) {
        if (voltage_mv <= levels[i].voltage_mv &&
            voltage_mv >= levels[i + 1].voltage_mv) {
            float ratio =
                (float)(voltage_mv - levels[i + 1].voltage_mv) /
                (float)(levels[i].voltage_mv - levels[i + 1].voltage_mv);

            return levels[i + 1].percentage +
                   ratio * (levels[i].percentage -
                            levels[i + 1].percentage);
        }
    }

    return 0.0f;
}

static bool battery_update_charging_state(
    board_battery_context_t *ctx,
    int filtered_voltage_mv
)
{
    if (!ctx->charging_trend_initialized) {
        ctx->charging_trend_reference_mv = filtered_voltage_mv;
        ctx->charging_trend_initialized = true;
        return false;
    }

    /*
     * Evaluate the voltage trend over three task samples (about 1.5 s).
     * This function receives the oversampled voltage before the slow EMA
     * display filter; ADC acquisition itself is unchanged.
     */
    ctx->charging_trend_sample_count++;
    if (ctx->charging_trend_sample_count <
        BOARD_BATTERY_CHARGING_TREND_WINDOW_SAMPLES) {
        return false;
    }

    int delta_mv =
        filtered_voltage_mv - ctx->charging_trend_reference_mv;

    ctx->charging_trend_reference_mv = filtered_voltage_mv;
    ctx->charging_trend_sample_count = 0;

    if (delta_mv >= BOARD_BATTERY_CHARGING_START_DELTA_MV) {
        if (ctx->charging_rise_window_count <
            BOARD_BATTERY_CHARGING_START_CONFIRM_WINDOWS) {
            ctx->charging_rise_window_count++;
        }
        ctx->charging_fall_window_count = 0;
    } else if (delta_mv <= -BOARD_BATTERY_CHARGING_STOP_DELTA_MV) {
        if (ctx->charging_fall_window_count <
            BOARD_BATTERY_CHARGING_STOP_CONFIRM_WINDOWS) {
            ctx->charging_fall_window_count++;
        }
        ctx->charging_rise_window_count = 0;
    } else {
        /*
         * A flat/uncertain window is not evidence that charging stopped.
         * Keep the current state and clear incomplete trend confirmations.
         */
        ctx->charging_rise_window_count = 0;
        ctx->charging_fall_window_count = 0;
    }

    ESP_LOGD(TAG, "Charging trend: delta=%d mV, state=%s",
             delta_mv,
             ctx->latest_data.is_charging ? "charging" : "not charging");

    if (!ctx->latest_data.is_charging &&
        ctx->charging_rise_window_count >=
            BOARD_BATTERY_CHARGING_START_CONFIRM_WINDOWS) {
        ctx->latest_data.is_charging = true;
        ctx->charging_rise_window_count = 0;
        ctx->charging_fall_window_count = 0;
        ESP_LOGI(TAG, "Charging detected (voltage trend: +%d mV)",
                 delta_mv);
        return true;
    }

    if (ctx->latest_data.is_charging &&
        ctx->charging_fall_window_count >=
            BOARD_BATTERY_CHARGING_STOP_CONFIRM_WINDOWS) {
        ctx->latest_data.is_charging = false;
        ctx->charging_rise_window_count = 0;
        ctx->charging_fall_window_count = 0;
        ESP_LOGI(TAG, "Charging stopped (voltage trend: %d mV)",
                 delta_mv);
        return true;
    }

    return false;
}

esp_err_t board_battery_init(board_battery_handle_t *handle)
{
    if (handle == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    *handle = NULL;

    board_battery_context_t *ctx = heap_caps_calloc(
        1,
        sizeof(board_battery_context_t),
        MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT
    );
    if (ctx == NULL) {
        return ESP_ERR_NO_MEM;
    }

    esp_err_t err;
    /* Get ADC peripheral handle from Board Manager */
    err = esp_board_manager_get_periph_handle(
        "adc_battery",
        (void **)&ctx->adc_periph
    );
    if (err != ESP_OK || ctx->adc_periph == NULL) {
        ESP_LOGE(TAG, "Failed to Get ADC peripheral: %s",
                 esp_err_to_name(err));
        heap_caps_free(ctx);
        return (err != ESP_OK) ? err : ESP_FAIL;
    }
    ESP_LOGI(TAG, "ADC peripheral handle retrieved: %p",
         (void *)ctx->adc_periph->oneshot);

    /* Get ADC peripheral configuration */
    err = esp_board_manager_get_periph_config(
        "adc_battery",
        (void **)&ctx->adc_config
    );
    if (err != ESP_OK || ctx->adc_config == NULL) {
        ESP_LOGE(TAG, "Failed to Get ADC peripheral config: %s",
                 esp_err_to_name(err));
        heap_caps_free(ctx);
        return (err != ESP_OK) ? err : ESP_FAIL;
    }
    ESP_LOGI(TAG, "ADC configuration retrieved successfully");
    ESP_LOGI(TAG, "  Role       : %d", ctx->adc_config->role);
    ESP_LOGI(TAG, "  Unit       : %d", ctx->adc_config->cfg.oneshot.unit_cfg.unit_id);
    ESP_LOGI(TAG, "  Channel    : %d", ctx->adc_config->cfg.oneshot.channel_id);
    ESP_LOGI(TAG, "  Attenuation: %d", ctx->adc_config->cfg.oneshot.chan_cfg.atten);
    ESP_LOGI(TAG, "  Bit Width  : %d", ctx->adc_config->cfg.oneshot.chan_cfg.bitwidth);

    /* Validate ADC One-shot mode */
    if (ctx->adc_config->role != ESP_BOARD_PERIPH_ROLE_ONESHOT ||
        ctx->adc_periph->oneshot == NULL) {
        ESP_LOGE(TAG, "ADC peripheral is not initialized in one-shot mode");
        heap_caps_free(ctx);
        return ESP_ERR_INVALID_STATE;
    }

    /* Create ADC Calibration */
    adc_cali_curve_fitting_config_t cali_config = {
        .unit_id = ctx->adc_config->cfg.oneshot.unit_cfg.unit_id,
        .chan = ctx->adc_config->cfg.oneshot.channel_id,
        .atten = ctx->adc_config->cfg.oneshot.chan_cfg.atten,
        .bitwidth = ctx->adc_config->cfg.oneshot.chan_cfg.bitwidth,
    };

    err = adc_cali_create_scheme_curve_fitting(
        &cali_config,
        &ctx->adc_cali_handle
    );
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to Create ADC Calibration: %s",
                 esp_err_to_name(err));
        heap_caps_free(ctx);
        return err;
    }
    ESP_LOGI(TAG, "ADC Calibration created successfully");

    ctx->mutex = xSemaphoreCreateMutexStatic(&ctx->mutex_buffer);
    if (ctx->mutex == NULL) {
        ESP_LOGE(TAG, "Failed to Create Battery Mutex");
        adc_cali_delete_scheme_curve_fitting(ctx->adc_cali_handle);
        heap_caps_free(ctx);
        return ESP_FAIL;
    }

    ctx->task_exit_sem = xSemaphoreCreateBinaryStatic(
        &ctx->task_exit_sem_buffer
    );
    if (ctx->task_exit_sem == NULL) {
        ESP_LOGE(TAG, "Failed to Create Task Exit Semaphore");
        adc_cali_delete_scheme_curve_fitting(ctx->adc_cali_handle);
        vSemaphoreDelete(ctx->mutex);
        heap_caps_free(ctx);
        return ESP_FAIL;
    }

    ctx->initialized = true;

    ctx->task = xTaskCreateStatic(
        board_battery_task,
        "board_battery_task",
        BOARD_BATTERY_TASK_STACK_DEPTH,
        ctx,
        BOARD_BATTERY_TASK_PRIORITY,
        ctx->task_stack,
        &ctx->task_buffer
    );
    if (ctx->task == NULL) {
        ESP_LOGE(TAG, "Failed to Create Battery Task");
        adc_cali_delete_scheme_curve_fitting(ctx->adc_cali_handle);
        vSemaphoreDelete(ctx->mutex);
        vSemaphoreDelete(ctx->task_exit_sem);
        heap_caps_free(ctx);
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "Battery Task created successfully");
    *handle = ctx;
    // Initialization logic for board battery
    return ESP_OK;
}

esp_err_t board_battery_deinit(board_battery_handle_t handle)
{
    if (handle == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    if (!handle->initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    handle->stopping = true;

    /* Wait for the task to exit */
    if (xSemaphoreTake(handle->task_exit_sem, portMAX_DELAY) != pdTRUE) {
        return ESP_FAIL;
    }

    vTaskSuspend(handle->task);
    vTaskDelete(handle->task);
    handle->task = NULL;

    adc_cali_delete_scheme_curve_fitting(handle->adc_cali_handle);
    vSemaphoreDelete(handle->mutex);
    vSemaphoreDelete(handle->task_exit_sem);
    heap_caps_free(handle);

    return ESP_OK;
}

static void board_battery_task(void *arg)
{
    board_battery_context_t *ctx = (board_battery_context_t *)arg;

    while (!ctx->stopping) {
        int voltage_mv = 0;
        int filtered_voltage_mv = 0;

        esp_err_t err = battery_read_voltage(ctx, &voltage_mv);
        if (err != ESP_OK) {
            ctx->read_error_count++;
            ESP_LOGE(TAG, "ADC read failed (%u/%u): %s",
                     ctx->read_error_count,
                     BOARD_BATTERY_MAX_READ_ERRORS,
                     esp_err_to_name(err));

            if (ctx->read_error_count >= BOARD_BATTERY_MAX_READ_ERRORS) {
                ESP_LOGE(TAG, "Battery initialization failed");
                err = esp_event_post(
                    BOARD_BATTERY_EVENT,
                    BOARD_BATTERY_EVENT_INIT_FAILED,
                    NULL,
                    0,
                    portMAX_DELAY
                );
                if (err != ESP_OK) {
                    ESP_LOGE(TAG, "Failed to post INIT_FAILED event: %s",
                             esp_err_to_name(err));
                }
                break;
            }
        } else {
            ctx->read_error_count = 0;

            err = battery_voltage_filter(
                ctx,
                voltage_mv,
                &filtered_voltage_mv
            );

            if (err == ESP_OK) {
                bool charging_changed = battery_update_charging_state(
                    ctx,
                    filtered_voltage_mv
                );

                ESP_LOGI(TAG, "Battery Voltage: %d mV",
                         filtered_voltage_mv);

                ctx->latest_data.voltage =
                    (float)filtered_voltage_mv / 1000.0f;

                float calculated_percentage =
                    battery_voltage_to_percentage(filtered_voltage_mv);

                if (!ctx->ready_event_posted) {
                    ctx->latest_data.percentage = calculated_percentage;

                    err = esp_event_post(
                        BOARD_BATTERY_EVENT,
                        BOARD_BATTERY_EVENT_READY,
                        &ctx->latest_data,
                        sizeof(ctx->latest_data),
                        portMAX_DELAY
                    );

                    if (err == ESP_OK) {
                        ctx->ready_event_posted = true;
                        ESP_LOGI(TAG,
                                 "Battery is ready: %.3f V, %.1f%%",
                                 ctx->latest_data.voltage,
                                 ctx->latest_data.percentage);
                    } else {
                        ESP_LOGE(TAG, "Failed to post READY event: %s",
                                 esp_err_to_name(err));
                    }
                } else {
                    /*
                     * Keep the displayed percentage monotonic:
                     * - Discharging / not charging: it can only decrease.
                     * - Charging: it can only increase.
                     */
                    if (ctx->latest_data.is_charging) {
                        if (calculated_percentage >
                            ctx->latest_data.percentage) {
                            ctx->latest_data.percentage =
                                calculated_percentage;
                        }
                    } else {
                        if (calculated_percentage <
                            ctx->latest_data.percentage) {
                            ctx->latest_data.percentage =
                                calculated_percentage;
                        }
                    }

                    if (charging_changed) {
                        err = esp_event_post(
                            BOARD_BATTERY_EVENT,
                            BOARD_BATTERY_EVENT_CHARGING_CHANGED,
                            &ctx->latest_data,
                            sizeof(ctx->latest_data),
                            portMAX_DELAY
                        );
                        if (err != ESP_OK) {
                            ESP_LOGE(TAG,
                                     "Failed to post CHARGING_CHANGED event: %s",
                                     esp_err_to_name(err));
                        }
                    }

                    err = esp_event_post(
                        BOARD_BATTERY_EVENT,
                        BOARD_BATTERY_EVENT_DATA_UPDATED,
                        &ctx->latest_data,
                        sizeof(ctx->latest_data),
                        portMAX_DELAY
                    );
                    if (err != ESP_OK) {
                        ESP_LOGE(TAG, "Failed to post battery data: %s",
                                 esp_err_to_name(err));
                    }
                }
            } else if (err != ESP_ERR_NOT_FINISHED) {
                ESP_LOGE(TAG, "Battery voltage filter failed: %s",
                         esp_err_to_name(err));
            }
        }

        vTaskDelay(pdMS_TO_TICKS(500));
    }

    xSemaphoreGive(ctx->task_exit_sem);
    vTaskSuspend(NULL);
}
