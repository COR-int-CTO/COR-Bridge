#pragma once

#include "esp_err.h"
#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>

/* COR OTA over the existing WebSocket transport, protocol v1. */
esp_err_t ota_ws_probe(uint32_t image_size);
esp_err_t ota_ws_start(uint32_t transfer_id, uint32_t image_size,
                       uint32_t chunk_size, const char *sha256_hex,
                       const char *image_type, bool filesystem_only);
esp_err_t ota_ws_receive_binary(const uint8_t *data, size_t len);
esp_err_t ota_ws_finish(uint32_t transfer_id, uint32_t image_size,
                        const char *sha256_hex);
void ota_ws_abort(void);
bool ota_ws_is_active(void);
bool ota_ws_session_pending(void);
