/*
 * SPDX-FileCopyrightText: 2025 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Initialize WiFi station on the ESP32-C5 companion (ESP-Hosted over SDIO)
 *
 * Creates the default STA netif and starts connecting in the background.
 * Requires CONFIG_WIFI_SSID to be set, otherwise returns ESP_ERR_INVALID_ARG.
 * Safe to call after eth_init() (network stack / event loop already created).
 *
 * @return ESP_OK on success
 */
esp_err_t wifi_init(void);

#ifdef __cplusplus
}
#endif
