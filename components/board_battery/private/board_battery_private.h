#ifndef BOARD_BATTERY_PRIVATE_H
#define BOARD_BATTERY_PRIVATE_H

#include "board_battery.h"

#include <stdbool.h>
#include <stdint.h>

#include "periph_adc.h"
#include "esp_adc/adc_cali.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

#define BOARD_BATTERY_TASK_STACK_SIZE    4096
#define BOARD_BATTERY_TASK_STACK_DEPTH   \
    (BOARD_BATTERY_TASK_STACK_SIZE / sizeof(StackType_t))

#define BOARD_BATTERY_TASK_PRIORITY      5
#define BOARD_BATTERY_NVS_NAMESPACE      "board_battery"

#define BOARD_BATTERY_MAX_READ_ERRORS    10
#define BOARD_BATTERY_VOLTAGE_FILTER_SAMPLES    9
#define BOARD_BATTERY_VOLTAGE_EMA_ALPHA         0.02f
#define BOARD_BATTERY_ADC_OVERSAMPLE_COUNT       32
#define BOARD_BATTERY_ADC_OVERSAMPLE_DELAY_MS    1
#define BOARD_BATTERY_ADC_SETTLE_DELAY_MS        10
#define BOARD_BATTERY_ADC_TRIM_COUNT             4
/* Physical battery divider: R1 from VBAT to ADC, R2 from ADC to GND. */
#define BOARD_BATTERY_DIVIDER_R1_OHM              68000
#define BOARD_BATTERY_DIVIDER_R2_OHM              100000
#define BOARD_BATTERY_DIVIDER_CAP_NF              10
/*
 * Fast charging-state trend detection:
 * - Evaluate the already acquired battery-voltage readings over 3 samples.
 * - The task samples every 500 ms, so a transition is evaluated in about
 *   1.5 seconds without changing the ADC acquisition or voltage filters.
 * - Use the unfiltered, oversampled voltage for this detector so the slow
 *   display EMA does not delay plug/unplug trend detection.
 * - A small dead band avoids reacting to single-mV fluctuations.
 */
#define BOARD_BATTERY_CHARGING_TREND_WINDOW_SAMPLES 3
#define BOARD_BATTERY_CHARGING_START_DELTA_MV       5
#define BOARD_BATTERY_CHARGING_STOP_DELTA_MV        5
#define BOARD_BATTERY_CHARGING_START_CONFIRM_WINDOWS 1
#define BOARD_BATTERY_CHARGING_STOP_CONFIRM_WINDOWS  1

typedef struct board_battery_context {
    /* Board Manager ADC */
    periph_adc_handle_t *adc_periph;
    periph_adc_config_t *adc_config;

    /* ADC Calibration */
    adc_cali_handle_t adc_cali_handle;

    /* Voltage Filter */
    int voltage_samples[BOARD_BATTERY_VOLTAGE_FILTER_SAMPLES];
    uint8_t voltage_sample_count;
    uint8_t voltage_sample_index;
    float voltage_ema;
    bool voltage_ema_initialized;
    uint8_t read_error_count;

    /* Charging Trend Detection */
    int charging_trend_reference_mv;
    uint8_t charging_trend_sample_count;
    uint8_t charging_rise_window_count;
    uint8_t charging_fall_window_count;
    bool charging_trend_initialized;

    /* FreeRTOS */
    StaticTask_t task_buffer;
    StackType_t task_stack[BOARD_BATTERY_TASK_STACK_DEPTH];
    StaticSemaphore_t task_exit_sem_buffer;
    SemaphoreHandle_t task_exit_sem;
    TaskHandle_t task;
    
    StaticSemaphore_t mutex_buffer;
    SemaphoreHandle_t mutex;

    /* Latest Battery Data */
    board_battery_event_data_t latest_data;

    /* State */
    bool initialized;
    bool stopping;
    bool ready_event_posted;

} board_battery_context_t;

#endif /* BOARD_BATTERY_PRIVATE_H */
