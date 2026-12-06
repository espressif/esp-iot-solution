/*
 * SPDX-FileCopyrightText: 2016-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdio.h>
#include "driver/gpio.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/portmacro.h"
#include "iot_knob.h"
#include "knob_gpio.h"
#include "knob_hal.h"
#include "soc/soc_caps.h"

static const char *TAG = "Knob";

#define KNOB_CHECK(a, str, ret_val)                          \
    if (!(a))                                                     \
    {                                                             \
        ESP_LOGE(TAG, "%s(%d): %s", __FUNCTION__, __LINE__, str); \
        return (ret_val);                                         \
    }

#define KNOB_CHECK_GOTO(a, str, label) if(!(a)) { \
        ESP_LOGE(TAG,"%s:%d (%s):%s", __FILE__, __LINE__, __FUNCTION__, str); \
        goto label; \
    }

#define CALL_EVENT_CB(ev)   if(knob->cb[ev])knob->cb[ev](knob, knob->usr_data[ev])

typedef enum {
    KNOB_CHECK = -1,                    /*!< Knob state: check whether the knob is in the right position  */
    KNOB_READY = 0,                     /*!< Knob state: ready*/
    KNOB_PHASE_A,                       /*!< Knob state: phase A arrives first */
    KNOB_PHASE_B,                       /*!< Knob state: phase B arrives first */
} knob_state_t;

typedef struct Knob {
    bool          encoder_a_change;                            /*<! true means Encoder A phase Inverted*/
    bool          encoder_b_change;                            /*<! true means Encoder B phase Inverted*/
    bool          enable_power_save;                           /*<! Enable power save function */
    uint8_t       default_direction;                           /*!< 0:positive increase   1:negative increase */
    knob_state_t  state;                                       /*!< knob state machine status */
    uint8_t       debounce_a_cnt;                              /*!< Encoder A phase debounce count */
    uint8_t       debounce_b_cnt;                              /*!< Encoder B phase debounce count */
    uint8_t       encoder_a_level;                             /*!< Encoder A phase current level */
    uint8_t       encoder_b_level;                             /*!< Encoder B phase current Level */
    knob_event_t  event;                                       /*!< Current event */
    uint16_t      ticks;                                       /*!< Timer interrupt count */
    int           count_value;                                 /*!< Knob count */
    uint8_t (*hal_knob_level)(void *hardware_data);            /*!< Get current level */
    const knob_hal_t *hal;                                     /*!< GPIO or RTC IO HAL */
    void          *encoder_a;                                  /*!< Encoder A phase gpio number */
    void          *encoder_b;                                  /*!< Encoder B phase gpio number */
    void          *usr_data[KNOB_EVENT_MAX];                   /*!< User data for event */
    knob_cb_t     cb[KNOB_EVENT_MAX];                          /*!< Event callback */
    struct Knob   *next;                                       /*!< Next pointer */
} knob_dev_t;

static knob_dev_t *s_head_handle = NULL;
static esp_timer_handle_t s_knob_timer_handle;
static bool s_is_timer_running = false;
static uint64_t s_pending_wake_disable_gpios = 0;
static portMUX_TYPE s_pending_wake_mux = portMUX_INITIALIZER_UNLOCKED;

#define TICKS_INTERVAL    CONFIG_KNOB_PERIOD_TIME_MS
#define DEBOUNCE_TICKS    CONFIG_KNOB_DEBOUNCE_TICKS
#define HIGH_LIMIT        CONFIG_KNOB_HIGH_LIMIT
#define LOW_LIMIT         CONFIG_KNOB_LOW_LIMIT
#define INACTIVE_TICKS    (CONFIG_KNOB_POWER_SAVE_INACTIVE_TIME_MS / TICKS_INTERVAL)

static void knob_handler(knob_dev_t *knob)
{
    uint8_t pha_value = knob->hal_knob_level(knob->encoder_a);
    uint8_t phb_value = knob->hal_knob_level(knob->encoder_b);
    if ((knob->state) > 0) {
        knob->ticks++;
    }

    if (pha_value != knob->encoder_a_level) {
        if (++(knob->debounce_a_cnt) >= DEBOUNCE_TICKS) {
            knob->encoder_a_change = true;
            knob->encoder_a_level = pha_value;
            knob->debounce_a_cnt = 0;
        }
    } else {
        knob->debounce_a_cnt = 0;
    }

    if (phb_value != knob->encoder_b_level) {
        if (++(knob->debounce_b_cnt) >= DEBOUNCE_TICKS) {
            knob->encoder_b_change = true;
            knob->encoder_b_level = phb_value;
            knob->debounce_b_cnt = 0;
        }
    } else {
        knob->debounce_b_cnt = 0;
    }

    switch (knob->state) {
    case KNOB_READY:
        if (knob->encoder_a_change) {
            knob->encoder_a_change = false;
            knob->ticks = 0;
            knob->state = KNOB_PHASE_A;
        } else if (knob->encoder_b_change) {
            knob->encoder_b_change = false;
            knob->ticks = 0;
            knob->state = KNOB_PHASE_B;
        } else {
            knob->event = KNOB_NONE;
        }
        break;

    case KNOB_PHASE_A:
        if (knob->encoder_b_change) {
            knob->encoder_b_change = false;
            if (knob->default_direction) {
                knob->count_value--;
                knob->event = KNOB_LEFT;
                CALL_EVENT_CB(KNOB_LEFT);
                if (knob->count_value <= LOW_LIMIT) {
                    knob->event = KNOB_L_LIM;
                    CALL_EVENT_CB(KNOB_L_LIM);
                    knob->count_value = 0;
                } else if (knob->count_value == 0) {
                    knob->event = KNOB_ZERO;
                    CALL_EVENT_CB(KNOB_ZERO);
                }
            } else {
                knob->count_value++;
                knob->event = KNOB_RIGHT;
                CALL_EVENT_CB(KNOB_RIGHT);
                if (knob->count_value >= HIGH_LIMIT) {
                    knob->event = KNOB_H_LIM;
                    CALL_EVENT_CB(KNOB_H_LIM);
                    knob->count_value = 0;
                } else if (knob->count_value == 0) {
                    knob->event = KNOB_ZERO;
                    CALL_EVENT_CB(KNOB_ZERO);
                }
            }
            knob->ticks = 0;
            knob->state = KNOB_READY;
        } else if (knob->encoder_a_change) {
            knob->encoder_a_change = false;
            knob->ticks = 0;
            knob->state = KNOB_READY;
        } else {
            knob->event = KNOB_NONE;
        }
        break;

    case KNOB_PHASE_B:
        if (knob->encoder_a_change) {
            knob->encoder_a_change = false;
            if (knob->default_direction) {
                knob->count_value++;
                knob->event = KNOB_RIGHT;
                CALL_EVENT_CB(KNOB_RIGHT);
                if (knob->count_value >= HIGH_LIMIT) {
                    knob->event = KNOB_H_LIM;
                    CALL_EVENT_CB(KNOB_H_LIM);
                    knob->count_value = 0;
                } else if (knob->count_value == 0) {
                    knob->event = KNOB_ZERO;
                    CALL_EVENT_CB(KNOB_ZERO);
                }
            } else {
                knob->count_value--;
                knob->event = KNOB_LEFT;
                CALL_EVENT_CB(KNOB_LEFT);
                if (knob->count_value <= LOW_LIMIT) {
                    knob->event = KNOB_L_LIM;
                    CALL_EVENT_CB(KNOB_L_LIM);
                    knob->count_value = 0;
                } else if (knob->count_value == 0) {
                    knob->event = KNOB_ZERO;
                    CALL_EVENT_CB(KNOB_ZERO);
                }
            }
            knob->ticks = 0;
            knob->state = KNOB_READY;
        } else if (knob->encoder_b_change) {
            knob->encoder_b_change = false;
            knob->ticks = 0;
            knob->state = KNOB_READY;
        } else {
            knob->event = KNOB_NONE;
        }
        break;

    case KNOB_CHECK:
        if (knob->encoder_a_level == knob->encoder_b_level) {
            knob->state = KNOB_READY;
            knob->encoder_a_change = false;
            knob->encoder_b_change = false;
        } else {
            knob->event = KNOB_NONE;
        }
        break;
    }
}

static void knob_cb(void *args)
{
    static uint32_t inactive_ticks = 0;
    knob_dev_t *target;
    bool enter_power_save_flag = true;
    uint64_t pending_wake_disable;

    portENTER_CRITICAL(&s_pending_wake_mux);
    pending_wake_disable = s_pending_wake_disable_gpios;
    s_pending_wake_disable_gpios = 0;
    portEXIT_CRITICAL(&s_pending_wake_mux);

    for (target = s_head_handle; target; target = target->next) {
        if (target->enable_power_save && target->hal) {
            uint32_t gpio_a = (uint32_t)target->encoder_a;
            uint32_t gpio_b = (uint32_t)target->encoder_b;
            if (pending_wake_disable & (1ULL << gpio_a)) {
                target->hal->wake_up_control(gpio_a, 0, false);
                pending_wake_disable &= ~(1ULL << gpio_a);
            }
            if (pending_wake_disable & (1ULL << gpio_b)) {
                target->hal->wake_up_control(gpio_b, 0, false);
                pending_wake_disable &= ~(1ULL << gpio_b);
            }
        }
    }

    for (target = s_head_handle; target; target = target->next) {
        knob_handler(target);
        if (!(target->enable_power_save && target->debounce_a_cnt == 0 && target->debounce_b_cnt == 0 && target->event == KNOB_NONE)) {
            enter_power_save_flag = false;
        }
    }
    if (enter_power_save_flag) {
        if (++inactive_ticks > INACTIVE_TICKS) {
            inactive_ticks = 0;
            /*!< Stop esp timer for power save */
            if (s_is_timer_running) {
                esp_timer_stop(s_knob_timer_handle);
                s_is_timer_running = false;
            }
            for (target = s_head_handle; target; target = target->next) {
                if (target->enable_power_save && target->hal) {
                    target->hal->wake_up_control((uint32_t)target->encoder_a, !target->encoder_a_level, true);
                    target->hal->wake_up_control((uint32_t)target->encoder_b, !target->encoder_b_level, true);
                    target->hal->set_intr((uint32_t)target->encoder_a, !(target->encoder_a_level == 0) ? GPIO_INTR_LOW_LEVEL : GPIO_INTR_HIGH_LEVEL);
                    target->hal->set_intr((uint32_t)target->encoder_b, !(target->encoder_b_level == 0) ? GPIO_INTR_LOW_LEVEL : GPIO_INTR_HIGH_LEVEL);
                    target->hal->intr_control((uint32_t)(target->encoder_a), true);
                    target->hal->intr_control((uint32_t)(target->encoder_b), true);
                }
            }
        }
    } else {
        inactive_ticks = 0;
    }
}

static void IRAM_ATTR knob_power_save_isr_handler(void* arg)
{
    gpio_num_t gpio_num = (gpio_num_t)(uint32_t)arg;

    portENTER_CRITICAL_ISR(&s_pending_wake_mux);
    s_pending_wake_disable_gpios |= (1ULL << gpio_num);
    portEXIT_CRITICAL_ISR(&s_pending_wake_mux);
    if (!s_is_timer_running && s_knob_timer_handle) {
        esp_timer_start_periodic(s_knob_timer_handle, TICKS_INTERVAL * 1000U);
        s_is_timer_running = true;
    }
    gpio_intr_disable(gpio_num);
}

static knob_handle_t iot_knob_create_with_hal(const knob_config_t *config, const knob_hal_t *hal)
{
    KNOB_CHECK(NULL != config, "config pointer can't be NULL!", NULL)
    KNOB_CHECK(NULL != hal, "hal pointer can't be NULL!", NULL)
    KNOB_CHECK(config->gpio_encoder_a != config->gpio_encoder_b, "encoder A can't be the same as encoder B", NULL);

    knob_dev_t *knob = (knob_dev_t *)calloc(1, sizeof(knob_dev_t));
    KNOB_CHECK(NULL != knob, "alloc knob failed", NULL);

    esp_err_t ret = ESP_OK;
    bool encoder_a_inited = false;
    bool encoder_b_inited = false;
    bool encoder_a_intr_inited = false;
    bool encoder_b_intr_inited = false;
    bool wake_up_a_inited = false;
    bool wake_up_b_inited = false;
    bool knob_linked = false;

    knob->hal = hal;
    ret = hal->init(config->gpio_encoder_a);
    KNOB_CHECK_GOTO(ESP_OK == ret, "encoder A gpio init failed", _encoder_deinit);
    encoder_a_inited = true;
    ret = hal->init(config->gpio_encoder_b);
    KNOB_CHECK_GOTO(ESP_OK == ret, "encoder B gpio init failed", _encoder_deinit);
    encoder_b_inited = true;

    knob->default_direction = config->default_direction;
    knob->hal_knob_level = hal->get_key_level;
    knob->encoder_a = (void *)(long)config->gpio_encoder_a;
    knob->encoder_b = (void *)(long)config->gpio_encoder_b;

    knob->encoder_a_level = knob->hal_knob_level(knob->encoder_a);
    knob->encoder_b_level = knob->hal_knob_level(knob->encoder_b);

    if (config->enable_power_save) {
        knob->enable_power_save = config->enable_power_save;
        ret = hal->init_intr(config->gpio_encoder_a, !(knob->encoder_a_level == 0) ? GPIO_INTR_LOW_LEVEL : GPIO_INTR_HIGH_LEVEL, knob_power_save_isr_handler, knob->encoder_a);
        KNOB_CHECK_GOTO(ESP_OK == ret, "encoder A intr init failed", _encoder_deinit);
        encoder_a_intr_inited = true;
        ret = hal->init_intr(config->gpio_encoder_b, !(knob->encoder_b_level == 0) ? GPIO_INTR_LOW_LEVEL : GPIO_INTR_HIGH_LEVEL, knob_power_save_isr_handler, knob->encoder_b);
        KNOB_CHECK_GOTO(ESP_OK == ret, "encoder B intr init failed", _encoder_deinit);
        encoder_b_intr_inited = true;

        ret = hal->wake_up_init(config->gpio_encoder_a, !knob->encoder_a_level);
        KNOB_CHECK_GOTO(ESP_OK == ret, "encoder A wake up gpio init failed", _encoder_deinit);
        wake_up_a_inited = true;
        ret = hal->wake_up_init(config->gpio_encoder_b, !knob->encoder_b_level);
        KNOB_CHECK_GOTO(ESP_OK == ret, "encoder B wake up gpio init failed", _encoder_deinit);
        wake_up_b_inited = true;
    }

    knob->state = KNOB_CHECK;
    knob->event = KNOB_NONE;

    knob->next = s_head_handle;
    s_head_handle = knob;
    knob_linked = true;

    if (!s_knob_timer_handle) {
        esp_timer_create_args_t knob_timer = {0};
        knob_timer.arg = NULL;
        knob_timer.callback = knob_cb;
        knob_timer.dispatch_method = ESP_TIMER_TASK;
        knob_timer.name = "knob_timer";
        ret = esp_timer_create(&knob_timer, &s_knob_timer_handle);
        KNOB_CHECK_GOTO(ESP_OK == ret, "knob timer create failed", _encoder_deinit);
    }

    if (!knob->enable_power_save && !s_is_timer_running) {
        esp_timer_start_periodic(s_knob_timer_handle, TICKS_INTERVAL * 1000U);
        s_is_timer_running = true;
    }

    ESP_LOGI(TAG, "Iot Knob Config Succeed, encoder A:%d, encoder B:%d, direction:%d, Version: %d.%d.%d", config->gpio_encoder_a, config->gpio_encoder_b, config->default_direction, KNOB_VER_MAJOR, KNOB_VER_MINOR, KNOB_VER_PATCH);
    return (knob_handle_t)knob;

_encoder_deinit:
    if (hal && knob) {
        if (knob_linked) {
            knob_dev_t **curr;
            for (curr = &s_head_handle; *curr;) {
                if (*curr == knob) {
                    *curr = knob->next;
                    break;
                }
                curr = &(*curr)->next;
            }
        }
        if (config->enable_power_save) {
            if (wake_up_b_inited) {
                hal->wake_up_control(config->gpio_encoder_b, 0, false);
            }
            if (wake_up_a_inited) {
                hal->wake_up_control(config->gpio_encoder_a, 0, false);
            }
            if (encoder_b_intr_inited) {
                gpio_isr_handler_remove(config->gpio_encoder_b);
            }
            if (encoder_a_intr_inited) {
                gpio_isr_handler_remove(config->gpio_encoder_a);
            }
        }
        if (encoder_b_inited) {
            hal->deinit(config->gpio_encoder_b);
        }
        if (encoder_a_inited) {
            hal->deinit(config->gpio_encoder_a);
        }
    }
    free(knob);
    return NULL;
}

knob_handle_t iot_knob_create(const knob_config_t *config)
{
    return iot_knob_create_with_hal(config, &knob_gpio_hal);
}

#if SOC_RTCIO_INPUT_OUTPUT_SUPPORTED
knob_handle_t iot_knob_create_rtc(const knob_config_t *config)
{
    return iot_knob_create_with_hal(config, &knob_rtc_hal);
}
#else
knob_handle_t iot_knob_create_rtc(const knob_config_t *config)
{
    (void)config;
    return NULL;
}
#endif

esp_err_t iot_knob_delete(knob_handle_t knob_handle)
{
    esp_err_t ret = ESP_OK;
    KNOB_CHECK(NULL != knob_handle, "Pointer of handle is invalid", ESP_ERR_INVALID_ARG);
    knob_dev_t *knob = (knob_dev_t *)knob_handle;
    KNOB_CHECK(NULL != knob->hal, "knob hal is invalid", ESP_ERR_INVALID_STATE);

    if (knob->enable_power_save) {
        knob->hal->intr_control((uint32_t)knob->encoder_a, false);
        knob->hal->intr_control((uint32_t)knob->encoder_b, false);
        knob->hal->wake_up_control((uint32_t)knob->encoder_a, 0, false);
        knob->hal->wake_up_control((uint32_t)knob->encoder_b, 0, false);
        gpio_isr_handler_remove((gpio_num_t)(uint32_t)knob->encoder_a);
        gpio_isr_handler_remove((gpio_num_t)(uint32_t)knob->encoder_b);
    }

    ret = knob->hal->deinit((uint32_t)knob->encoder_a);
    KNOB_CHECK(ESP_OK == ret, "encoder A gpio deinit failed", ESP_FAIL);
    ret = knob->hal->deinit((uint32_t)knob->encoder_b);
    KNOB_CHECK(ESP_OK == ret, "encoder B gpio deinit failed", ESP_FAIL);

    knob_dev_t **curr;
    for (curr = &s_head_handle; *curr;) {
        knob_dev_t *entry = *curr;
        if (entry == knob) {
            *curr = entry->next;
            free(entry);
            break;
        } else {
            curr = &entry->next;
        }
    }

    uint16_t number = 0;
    knob_dev_t *target = s_head_handle;
    while (target) {
        target = target->next;
        number++;
    }
    ESP_LOGD(TAG, "remain knob number=%d", number);

    if (0 == number && s_knob_timer_handle) { /**<  if all knob is deleted, stop and delete the timer */
        if (s_is_timer_running) {
            esp_timer_stop(s_knob_timer_handle);
            s_is_timer_running = false;
        }
        ret = esp_timer_delete(s_knob_timer_handle);
        if (ret == ESP_OK) {
            s_knob_timer_handle = NULL;
        }
    }

    return ret;
}

esp_err_t iot_knob_register_cb(knob_handle_t knob_handle, knob_event_t event, knob_cb_t cb, void *usr_data)
{
    KNOB_CHECK(NULL != knob_handle, "Pointer of handle is invalid", ESP_ERR_INVALID_ARG);
    KNOB_CHECK(event < KNOB_EVENT_MAX, "event is invalid", ESP_ERR_INVALID_ARG);
    knob_dev_t *knob = (knob_dev_t *) knob_handle;
    knob->cb[event] = cb;
    knob->usr_data[event] = usr_data;
    return ESP_OK;
}

esp_err_t iot_knob_unregister_cb(knob_handle_t knob_handle, knob_event_t event)
{
    KNOB_CHECK(NULL != knob_handle, "Pointer of handle is invalid", ESP_ERR_INVALID_ARG);
    KNOB_CHECK(event < KNOB_EVENT_MAX, "event is invalid", ESP_ERR_INVALID_ARG);
    knob_dev_t *knob = (knob_dev_t *) knob_handle;
    knob->cb[event] = NULL;
    knob->usr_data[event] = NULL;
    return ESP_OK;
}

knob_event_t iot_knob_get_event(knob_handle_t knob_handle)
{
    KNOB_CHECK(NULL != knob_handle, "Pointer of handle is invalid", ESP_ERR_INVALID_ARG);
    knob_dev_t *knob = (knob_dev_t *) knob_handle;
    return knob->event;
}

int iot_knob_get_count_value(knob_handle_t knob_handle)
{
    KNOB_CHECK(NULL != knob_handle, "Pointer of handle is invalid", ESP_ERR_INVALID_ARG);
    knob_dev_t *knob = (knob_dev_t *) knob_handle;
    return knob->count_value;
}

esp_err_t iot_knob_clear_count_value(knob_handle_t knob_handle)
{
    KNOB_CHECK(NULL != knob_handle, "Pointer of handle is invalid", ESP_ERR_INVALID_ARG);
    knob_dev_t *knob = (knob_dev_t *) knob_handle;
    knob->count_value = 0;
    return ESP_OK;
}

esp_err_t iot_knob_resume(void)
{
    KNOB_CHECK(s_knob_timer_handle, "knob timer handle is invalid", ESP_ERR_INVALID_STATE);
    KNOB_CHECK(!s_is_timer_running, "knob timer is already running", ESP_ERR_INVALID_STATE);

    esp_err_t err = esp_timer_start_periodic(s_knob_timer_handle, TICKS_INTERVAL * 1000U);
    KNOB_CHECK(ESP_OK == err, "knob timer start failed", ESP_FAIL);
    s_is_timer_running = true;
    return ESP_OK;
}

esp_err_t iot_knob_stop(void)
{
    KNOB_CHECK(s_knob_timer_handle, "knob timer handle is invalid", ESP_ERR_INVALID_STATE);
    KNOB_CHECK(s_is_timer_running, "knob timer is not running", ESP_ERR_INVALID_STATE);

    esp_err_t err = esp_timer_stop(s_knob_timer_handle);
    KNOB_CHECK(ESP_OK == err, "knob timer stop failed", ESP_FAIL);
    s_is_timer_running = false;
    return ESP_OK;
}
