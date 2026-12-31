#pragma once

#include "esp_codec_dev.h"
#include "esp_err.h"

esp_err_t waveshare_keys_init(esp_codec_dev_handle_t codec);
void waveshare_set_volume(uint32_t volume);
