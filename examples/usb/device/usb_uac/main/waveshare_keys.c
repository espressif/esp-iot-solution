#include "sdkconfig.h"
#if CONFIG_ESP_BOARD_WAVESHARE_ESP32_S3_AUDIO && CONFIG_UAC_SPEAKER_CHANNEL_NUM > 0
#include "waveshare_keys.h"
#include "esp_board_manager_includes.h"
#include "esp_check.h"
#include "esp_io_expander.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "tusb.h"

#define PLUS (1U << 9)
#define SET  (1U << 10)
#define MINUS (1U << 11)
#define KEYS (PLUS | SET | MINUS)
static const char *TAG = "volume_keys";
static esp_codec_dev_handle_t speaker;
static SemaphoreHandle_t lock;
static uint8_t level;

static void apply_volume(int value)
{
    value = value < 0 ? 0 : value > 100 ? 100 : value;
    if (esp_codec_dev_set_out_vol(speaker, value) == ESP_CODEC_DEV_OK) {
        level = value;
    } else {
        ESP_LOGE(TAG, "Failed to set volume to %d", value);
    }
}

void waveshare_set_volume(uint32_t volume)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    apply_volume(volume > 100 ? 100 : (int)volume);
    xSemaphoreGive(lock);
}

static void poll_keys(void *expander)
{
    uint32_t previous = KEYS, stable = KEYS;
    bool reported = false;
    for (;;) {
        uint32_t pins;
        if (esp_io_expander_get_level(expander, KEYS, &pins) != ESP_OK) {
            ESP_LOGW(TAG, "Could not read keys");
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        pins &= KEYS;
        if (pins == previous && pins != stable) {
            uint32_t pressed = stable & ~pins;
            stable = pins;
            xSemaphoreTake(lock, portMAX_DELAY);
            if (pressed == PLUS || pressed == MINUS) {
                apply_volume(level + (pressed == PLUS ? 5 : -5));
            }
            xSemaphoreGive(lock);
        }
        previous = pins;
        bool down = !(stable & SET);
        if (down != reported && tud_hid_ready()) {
            uint16_t usage = down ? HID_USAGE_CONSUMER_RECORD : 0;
            if (tud_hid_report(0, &usage, sizeof(usage))) {
                reported = down;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(25));
    }
}

esp_err_t waveshare_keys_init(esp_codec_dev_handle_t codec)
{
    esp_io_expander_handle_t *expander = NULL;
    ESP_RETURN_ON_ERROR(esp_board_manager_get_device_handle("gpio_expander", (void **)&expander),
                        TAG, "Get expander");
    ESP_RETURN_ON_FALSE(expander && *expander, ESP_ERR_INVALID_STATE, TAG, "Missing expander");
    ESP_RETURN_ON_ERROR(esp_io_expander_set_dir(*expander, KEYS, IO_EXPANDER_INPUT), TAG, "Configure keys");
    speaker = codec;
    lock = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(lock, ESP_ERR_NO_MEM, TAG, "Create volume lock");
    waveshare_set_volume(60);
    return xTaskCreate(poll_keys, "volume_keys", 4096, *expander, 2, NULL) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}
#endif
