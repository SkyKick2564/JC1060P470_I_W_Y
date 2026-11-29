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
#define BOARD_BATTERY_VOLTAGE_EMA_ALPHA         0.25f
#define BOARD_BATTERY_CHARGING_TREND_COUNT      3
#define BOARD_BATTERY_CHARGING_TREND_DEADBAND_MV 1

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
    float charging_trend_ema_mv;
    int last_charging_trend_mv;
    uint8_t charging_rise_count;
    uint8_t charging_non_rise_count;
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
