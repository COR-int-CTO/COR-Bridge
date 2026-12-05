#include "ota_ws.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <inttypes.h>

#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "esp_littlefs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "mbedtls/sha256.h"
#include "websocket_client.h"
#include "event_log.h"

#define OTA_WS_MAGIC_0 'C'
#define OTA_WS_MAGIC_1 'O'
#define OTA_WS_MAGIC_2 'R'
#define OTA_WS_MAGIC_3 '1'
#define OTA_WS_VERSION 1
#define OTA_WS_TYPE_DATA 1
#define OTA_WS_HEADER_SIZE 28
#define OTA_WS_MAX_CHUNK 1024
#define OTA_WS_PACKET_SIZE (OTA_WS_HEADER_SIZE + OTA_WS_MAX_CHUNK)
#define OTA_WS_TASK_STACK 5120
#define OTA_WS_TASK_PRIORITY 5
#define OTA_WS_FLASH_SECTOR_SIZE 4096U

static const char *TAG = "OTA_WS";

typedef struct {
    size_t len;
    uint32_t generation;
    uint8_t bytes[OTA_WS_PACKET_SIZE];
} ota_ws_packet_t;

static QueueHandle_t s_queue;
static TaskHandle_t s_writer_task;
static SemaphoreHandle_t s_ota_mutex;
static portMUX_TYPE s_ota_mutex_init_mux = portMUX_INITIALIZER_UNLOCKED;
static uint32_t s_ota_generation = 1;

static esp_err_t ota_ws_mutex_init(void)
{
    portENTER_CRITICAL(&s_ota_mutex_init_mux);
    bool ready = (s_ota_mutex != NULL);
    portEXIT_CRITICAL(&s_ota_mutex_init_mux);
    if (ready) return ESP_OK;

    SemaphoreHandle_t created = xSemaphoreCreateMutex();
    if (!created) return ESP_ERR_NO_MEM;

    portENTER_CRITICAL(&s_ota_mutex_init_mux);
    if (!s_ota_mutex) {
        s_ota_mutex = created;
        created = NULL;
    }
    portEXIT_CRITICAL(&s_ota_mutex_init_mux);

    if (created) vSemaphoreDelete(created);
    return ESP_OK;
}

static bool ota_ws_lock(void)
{
    return ota_ws_mutex_init() == ESP_OK &&
           xSemaphoreTake(s_ota_mutex, portMAX_DELAY) == pdTRUE;
}

static void ota_ws_unlock(void)
{
    xSemaphoreGive(s_ota_mutex);
}
/* Буфер OTA-кадра хранится в static RAM, а не в стеке writer task. */
static ota_ws_packet_t s_writer_packet;
#define OTA_WS_IMAGE_FIRMWARE 0
#define OTA_WS_IMAGE_FILESYSTEM 1
static const esp_partition_t *s_partition;
static esp_ota_handle_t s_ota_handle;
static uint8_t s_image_type = OTA_WS_IMAGE_FIRMWARE;
static bool s_fs_unmounted;
static bool s_fs_phase_done;
static bool s_filesystem_only;
static uint32_t s_bundle_transfer_id;
static mbedtls_sha256_context s_sha;
static bool s_sha_initialized;
static volatile bool s_active;
static bool s_failed;
static uint32_t s_transfer_id;
static uint32_t s_image_size;
static uint32_t s_chunk_size;
static uint32_t s_next_sequence;
static uint32_t s_next_offset;
static char s_expected_sha256[65];
static volatile bool s_ready_pending;
static char s_ready_msg[160];

static void ota_ws_log_memory(const char *phase)
{
    size_t free_now = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    size_t min_free = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    ESP_LOGI(TAG, "OTA memory [%s]: free=%u min=%u largest=%u",
             phase, (unsigned)free_now, (unsigned)min_free, (unsigned)largest);
}

static esp_err_t ota_ws_probe_locked(uint32_t image_size)
{
    if (s_active || s_fs_unmounted || image_size == 0) {
        return ESP_ERR_INVALID_STATE;
    }
    const esp_partition_t *partition = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_LITTLEFS, "storage");
    if (!partition || image_size > partition->size) {
        return ESP_ERR_INVALID_SIZE;
    }
    size_t total = 0, used = 0;
    esp_err_t info_err = s_fs_unmounted
        ? ESP_ERR_INVALID_STATE
        : esp_littlefs_info("storage", &total, &used);
    if (info_err == ESP_OK && (total == 0 || total > partition->size || used > total)) {
        return ESP_ERR_INVALID_SIZE;
    }
    if (info_err != ESP_OK) {
        /* A damaged/unmounted filesystem can still be recovered by replacing
           the complete storage image. The probe must never mount, format,
           unregister, or erase it. */
        ESP_LOGW(TAG, "LittleFS probe: existing filesystem unavailable (%s); "
                      "partition replacement remains possible",
                 esp_err_to_name(info_err));
    }
    ESP_LOGI(TAG, "LittleFS OTA probe OK: partition=%" PRIu32
                  ", existing_total=%u, existing_used=%u, incoming=%" PRIu32,
             (uint32_t)partition->size, (unsigned)total, (unsigned)used, image_size);
    return ESP_OK;
}

static esp_err_t ota_ws_remount_littlefs(void)
{
    esp_vfs_littlefs_conf_t conf = {
        .base_path = "/littlefs",
        .partition_label = "storage",
        .format_if_mount_failed = false,
        .dont_mount = false,
    };
    esp_err_t err = esp_vfs_littlefs_register(&conf);
    if (err != ESP_OK) {
        return err;
    }

    size_t total = 0;
    size_t used = 0;
    err = esp_littlefs_info("storage", &total, &used);
    if (err != ESP_OK) {
        (void)esp_vfs_littlefs_unregister("storage");
    }
    return err;
}

static uint16_t read_be16(const uint8_t *p)
{
    return ((uint16_t)p[0] << 8) | p[1];
}

static uint32_t read_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | p[3];
}

static uint32_t crc32_ieee(const uint8_t *data, size_t len)
{
    uint32_t crc = 0xFFFFFFFFU;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (unsigned bit = 0; bit < 8; ++bit) {
            crc = (crc >> 1) ^ (0xEDB88320U & (uint32_t)-(int32_t)(crc & 1U));
        }
    }
    return ~crc;
}

static bool send_control_json(const char *msg)
{
    /* ACK/READY are protocol-critical. Wait for TLS headroom rather than
       silently dropping them under transient heap pressure. */
    for (unsigned attempt = 0; attempt < 100; ++attempt) {
        size_t largest = heap_caps_get_largest_free_block(
            MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (largest >= 6000 && websocket_client_send_wait(msg)) {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    ESP_LOGE(TAG, "Unable to send OTA control message: insufficient WS/TLS headroom");
    return false;
}

static void send_error(const char *reason)
{
    char msg[192];
    snprintf(msg, sizeof(msg),
             "{\"command_type\":\"ota_ws_error\","
             "\"protocol_version\":1,\"transfer_id\":%" PRIu32 ","
             "\"reason\":\"%s\"}", s_transfer_id, reason);
    (void)websocket_send_text(msg);
}

static bool send_ack(uint32_t sequence, uint32_t next_sequence,
                     uint32_t next_offset)
{
    char msg[224];
    snprintf(msg, sizeof(msg),
             "{\"command_type\":\"ota_ws_ack\","
             "\"protocol_version\":1,\"transfer_id\":%" PRIu32 ","
             "\"sequence\":%" PRIu32 ",\"next_sequence\":%" PRIu32 ","
             "\"next_offset\":%" PRIu32 ",\"status\":\"ok\"}",
             s_transfer_id, sequence, next_sequence, next_offset);
    return send_control_json(msg);
}

/* Предварительное объявление: writer_task использует функцию до её определения. */
static void ota_ws_abort_internal(void);

static void writer_task(void *arg)
{
    (void)arg;
    for (;;) {
        if (!ota_ws_lock()) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        bool ready_pending = s_ready_pending;
        bool ready_sent = true;
        if (ready_pending) {
            ready_sent = send_control_json(s_ready_msg);
            if (ready_sent) s_ready_pending = false;
        }
        ota_ws_unlock();

        if (!ready_sent) {
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }

        if (xQueueReceive(s_queue, &s_writer_packet, portMAX_DELAY) != pdTRUE) {
            continue;
        }

        if (!ota_ws_lock()) continue;
        if (s_writer_packet.len == 0 ||
            s_writer_packet.generation != s_ota_generation ||
            !s_active || s_failed) {
            ota_ws_unlock();
            continue;
        }

        const uint8_t *p = s_writer_packet.bytes;
        const uint8_t *payload = p + OTA_WS_HEADER_SIZE;
        uint32_t sequence = read_be32(p + 12);
        uint32_t offset = read_be32(p + 16);
        uint16_t payload_len = read_be16(p + 20);

        if (sequence != s_next_sequence || offset != s_next_offset ||
            payload_len == 0 || payload_len > s_chunk_size ||
            payload_len > s_image_size - s_next_offset) {
            send_error("sequence_or_length");
            ota_ws_abort_internal();
            websocket_enable_reconnect();
            ota_ws_unlock();
            continue;
        }

        esp_err_t err = (s_image_type == OTA_WS_IMAGE_FILESYSTEM)
            ? esp_partition_write(s_partition, offset, payload, payload_len)
            : esp_ota_write(s_ota_handle, payload, payload_len);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_ota_write failed: %s", esp_err_to_name(err));
            send_error("flash_write");
            ota_ws_abort_internal();
            websocket_enable_reconnect();
            ota_ws_unlock();
            continue;
        }

        if (mbedtls_sha256_update(&s_sha, payload, payload_len) != 0) {
            send_error("sha256_update");
            ota_ws_abort_internal();
            websocket_enable_reconnect();
            ota_ws_unlock();
            continue;
        }

        s_next_sequence++;
        s_next_offset += payload_len;
        if (!send_ack(sequence, s_next_sequence, s_next_offset)) {
            ota_ws_abort_internal();
            websocket_enable_reconnect();
            ota_ws_unlock();
            continue;
        }
        ota_ws_unlock();
    }
}

static bool ota_ws_is_active_locked(void)
{
    return s_active;
}

static bool ota_ws_session_pending_locked(void)
{
    /* Remain reconnect-protected between LittleFS completion and firmware start. */
    return s_active || s_fs_phase_done;
}

static void ota_ws_abort_internal(void)
{
    ++s_ota_generation;
    if (s_ota_generation == 0) ++s_ota_generation;
    if (s_ota_handle) {
        esp_ota_abort(s_ota_handle);
        s_ota_handle = 0;
    }
    if (s_sha_initialized) {
        mbedtls_sha256_free(&s_sha);
        s_sha_initialized = false;
    }
    if (s_fs_unmounted) {
        esp_err_t mount_err = ota_ws_remount_littlefs();
        if (mount_err == ESP_OK) {
            s_fs_unmounted = false;
            ESP_LOGW(TAG, "LittleFS remounted after OTA abort");
        } else {
            ESP_LOGE(TAG, "LittleFS remount after OTA abort failed: %s", esp_err_to_name(mount_err));
        }
    }
    if (s_queue) {
        xQueueReset(s_queue);
    }
    s_partition = NULL;
    s_active = false;
    s_failed = false;
    s_ready_pending = false;
    s_transfer_id = 0;
    s_image_size = 0;
    s_chunk_size = 0;
    s_next_sequence = 0;
    s_next_offset = 0;
    s_image_type = OTA_WS_IMAGE_FIRMWARE;
    s_filesystem_only = false;
    memset(s_expected_sha256, 0, sizeof(s_expected_sha256));
}

static esp_err_t ota_ws_start_locked(uint32_t transfer_id, uint32_t image_size,
                       uint32_t chunk_size, const char *sha256_hex,
                       const char *image_type, bool filesystem_only)
{
    if (s_active || !transfer_id || !image_size ||
        chunk_size == 0 || chunk_size > OTA_WS_MAX_CHUNK ||
        !sha256_hex || strlen(sha256_hex) != 64 || !image_type ||
        (strcmp(image_type, "firmware") != 0 && strcmp(image_type, "filesystem") != 0) ||
        (filesystem_only && strcmp(image_type, "filesystem") != 0)) {
        return ESP_ERR_INVALID_ARG;
    }

    /* Validate the digest string before any destructive filesystem operation. */
    for (size_t i = 0; i < 64; ++i) {
        char ch = sha256_hex[i];
        if (!((ch >= '0' && ch <= '9') ||
              (ch >= 'a' && ch <= 'f') ||
              (ch >= 'A' && ch <= 'F'))) {
            return ESP_ERR_INVALID_ARG;
        }
    }

    ota_ws_abort_internal();
    s_filesystem_only = filesystem_only;

    if (strcmp(image_type, "filesystem") == 0) {
        /* A new filesystem phase invalidates any previously completed bundle phase. */
        s_fs_phase_done = false;
        s_bundle_transfer_id = transfer_id;
        s_partition = esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                                ESP_PARTITION_SUBTYPE_DATA_LITTLEFS,
                                                "storage");
        if (!s_partition || image_size > s_partition->size) {
            ESP_LOGE(TAG, "LittleFS image does not fit storage partition");
            return ESP_ERR_INVALID_SIZE;
        }
        if (!s_fs_unmounted) {
            esp_err_t unmount_err = esp_vfs_littlefs_unregister("storage");
            if (unmount_err != ESP_OK) {
                ESP_LOGE(TAG, "LittleFS unmount failed: %s", esp_err_to_name(unmount_err));
                return unmount_err;
            }
            s_fs_unmounted = true;
        } else {
            ESP_LOGW(TAG, "LittleFS is already unmounted; continuing with partition replacement");
        }
        uint32_t erase_size = (image_size + OTA_WS_FLASH_SECTOR_SIZE - 1U) & ~(OTA_WS_FLASH_SECTOR_SIZE - 1U);
        esp_err_t erase_err = esp_partition_erase_range(s_partition, 0, erase_size);
        if (erase_err != ESP_OK) {
            ESP_LOGE(TAG, "LittleFS erase failed: %s", esp_err_to_name(erase_err));
            ota_ws_abort_internal();
            return erase_err;
        }
        s_image_type = OTA_WS_IMAGE_FILESYSTEM;
    } else {
        if (!s_fs_phase_done || s_bundle_transfer_id != transfer_id) {
            ESP_LOGE(TAG, "Firmware image must follow the filesystem image in the same bundle");
            return ESP_ERR_INVALID_STATE;
        }
        s_partition = esp_ota_get_next_update_partition(NULL);
        if (!s_partition || image_size > s_partition->size) {
            ESP_LOGE(TAG, "Firmware image does not fit OTA partition");
            return ESP_ERR_INVALID_SIZE;
        }
        s_image_type = OTA_WS_IMAGE_FIRMWARE;
    }

    for (size_t i = 0; i < 64; ++i) {
        char ch = sha256_hex[i];
        s_expected_sha256[i] = (ch >= 'A' && ch <= 'F')
                                   ? (char)(ch - 'A' + 'a') : ch;
    }
    s_expected_sha256[64] = '\0';

    esp_err_t err = ESP_OK;
    if (s_image_type == OTA_WS_IMAGE_FIRMWARE) {
        err = esp_ota_begin(s_partition, image_size, &s_ota_handle);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_ota_begin failed: %s", esp_err_to_name(err));
            s_ota_handle = 0;
            return err;
        }
    }

    mbedtls_sha256_init(&s_sha);
    s_sha_initialized = true;
    if (mbedtls_sha256_starts(&s_sha, 0) != 0) {
        ota_ws_abort_internal();
        return ESP_FAIL;
    }

    if (!s_queue) {
        s_queue = xQueueCreate(1, sizeof(ota_ws_packet_t));
        if (!s_queue) {
            ota_ws_abort_internal();
            return ESP_ERR_NO_MEM;
        }
    } else {
        xQueueReset(s_queue);
    }

    s_transfer_id = transfer_id;
    s_image_size = image_size;
    s_chunk_size = chunk_size;
    s_next_sequence = 0;
    s_next_offset = 0;
    s_failed = false;
    s_active = true;

    if (!s_writer_task &&
        xTaskCreate(writer_task, "ota_ws_writer", OTA_WS_TASK_STACK,
                    NULL, OTA_WS_TASK_PRIORITY, &s_writer_task) != pdPASS) {
        ota_ws_abort_internal();
        return ESP_ERR_NO_MEM;
    }

    evt_log(EVT_OTA_START, 0, 0);
    snprintf(s_ready_msg, sizeof(s_ready_msg),
             "{\"command_type\":\"ota_ws_ready\","
             "\"protocol_version\":1,\"transfer_id\":%" PRIu32
             ",\"next_sequence\":0,\"next_offset\":0}",
             transfer_id);
    s_ready_pending = true;
    if (s_writer_task) {
        ota_ws_packet_t wake = { .len = 0 };
        (void)xQueueSend(s_queue, &wake, 0);
    }
    ESP_LOGW(TAG, "WSS OTA started: type=%s transfer=%" PRIu32 ", size=%" PRIu32
                  ", chunk=%" PRIu32 ", partition=%s",
             image_type, transfer_id, image_size, chunk_size, s_partition->label);
    ota_ws_log_memory("image_start");
    return ESP_OK;
}

static esp_err_t ota_ws_receive_binary_locked(const uint8_t *data, size_t len)
{
    if (!s_active || s_failed || !data || len < OTA_WS_HEADER_SIZE ||
        len > OTA_WS_PACKET_SIZE) {
        return ESP_ERR_INVALID_STATE;
    }

    if (data[0] != OTA_WS_MAGIC_0 || data[1] != OTA_WS_MAGIC_1 ||
        data[2] != OTA_WS_MAGIC_2 || data[3] != OTA_WS_MAGIC_3 ||
        data[4] != OTA_WS_VERSION || data[5] != OTA_WS_TYPE_DATA ||
        read_be16(data + 6) != 0 || read_be16(data + 22) != 0) {
        return ESP_ERR_INVALID_ARG;
    }

    uint32_t transfer_id = read_be32(data + 8);
    uint16_t payload_len = read_be16(data + 20);
    uint32_t expected_crc = read_be32(data + 24);

    if (transfer_id != s_transfer_id ||
        payload_len == 0 || payload_len > s_chunk_size ||
        len != OTA_WS_HEADER_SIZE + payload_len ||
        crc32_ieee(data + OTA_WS_HEADER_SIZE, payload_len) != expected_crc) {
        send_error("frame_validation");
        return ESP_ERR_INVALID_CRC;
    }

    ota_ws_packet_t packet;
    packet.len = len;
    packet.generation = s_ota_generation;
    memcpy(packet.bytes, data, len);

    if (xQueueSend(s_queue, &packet, 0) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    return ESP_OK;
}

static esp_err_t ota_ws_finish_locked(uint32_t transfer_id, uint32_t image_size,
                        const char *sha256_hex)
{
    uint8_t digest[32];
    char digest_hex[65];
    static const char hex[] = "0123456789abcdef";

    if (!s_active || s_failed || transfer_id != s_transfer_id ||
        image_size != s_image_size || s_next_offset != s_image_size ||
        !sha256_hex || strlen(sha256_hex) != 64 ||
        strcasecmp(sha256_hex, s_expected_sha256) != 0) {
        send_error("incomplete_or_metadata_mismatch");
        ota_ws_abort_internal();
        return ESP_ERR_INVALID_STATE;
    }

    if (mbedtls_sha256_finish(&s_sha, digest) != 0) {
        send_error("sha256_finish");
        ota_ws_abort_internal();
        return ESP_FAIL;
    }
    for (size_t i = 0; i < sizeof(digest); ++i) {
        digest_hex[i * 2] = hex[digest[i] >> 4];
        digest_hex[i * 2 + 1] = hex[digest[i] & 0x0F];
    }
    digest_hex[64] = '\0';

    if (strcmp(digest_hex, s_expected_sha256) != 0) {
        send_error("sha256_mismatch");
        ota_ws_abort_internal();
        return ESP_ERR_INVALID_CRC;
    }

    mbedtls_sha256_free(&s_sha);
    s_sha_initialized = false;
    ota_ws_log_memory("image_verified");

    if (s_image_type == OTA_WS_IMAGE_FILESYSTEM) {
        bool filesystem_only_completed = s_filesystem_only;
        char msg[224];
        snprintf(msg, sizeof(msg),
                 "{\"command_type\":\"ota_ws_image_complete\",\"protocol_version\":1,"
                 "\"transfer_id\":%" PRIu32 ",\"image_type\":\"filesystem\","
                 "\"size_bytes\":%" PRIu32 ",\"sha256\":\"%s\"}",
                 s_transfer_id, s_image_size, digest_hex);
        s_active = false;
        s_next_offset = 0;
        s_next_sequence = 0;
        if (s_fs_unmounted) {
            esp_err_t mount_err = ota_ws_remount_littlefs();
            if (mount_err != ESP_OK) {
                send_error("littlefs_remount");
                ota_ws_abort_internal();
                return mount_err;
            }
            s_fs_unmounted = false;
        }
        if (filesystem_only_completed) {
            /* This was an explicitly isolated LittleFS pass. Leave the device
               online and reconnectable; Firmware is a separately approved phase. */
            s_fs_phase_done = false;
            s_bundle_transfer_id = 0;
            s_filesystem_only = false;
            websocket_enable_reconnect();
            ESP_LOGW(TAG, "LittleFS-only OTA verified; WebSocket reconnect re-enabled");
        } else {
            s_fs_phase_done = true;
        }
        if (!send_control_json(msg)) {
            ota_ws_abort_internal();
            return ESP_FAIL;
        }
        if (filesystem_only_completed) {
            ESP_LOGW(TAG, "LittleFS-only image verified and remounted");
        } else {
            ESP_LOGW(TAG, "LittleFS image written and remounted; waiting for firmware image");
        }
        return ESP_OK;
    }

    esp_err_t err = esp_ota_end(s_ota_handle);
    s_ota_handle = 0;
    if (err != ESP_OK) {
        send_error("image_validation");
        ota_ws_abort_internal();
        return err;
    }

    err = esp_ota_set_boot_partition(s_partition);
    if (err != ESP_OK) {
        send_error("set_boot_partition");
        ota_ws_abort_internal();
        return err;
    }

    char msg[192];
    snprintf(msg, sizeof(msg),
             "{\"command_type\":\"ota_ws_complete\","
             "\"protocol_version\":1,\"transfer_id\":%" PRIu32 ","
             "\"size_bytes\":%" PRIu32 ",\"sha256\":\"%s\"}",
             s_transfer_id, s_image_size, digest_hex);
    (void)send_control_json(msg);

    ESP_LOGW(TAG, "WSS OTA complete; rebooting");
    evt_log(EVT_OTA_DONE, 0, 0);
    evt_log_flush();
    s_active = false;
    vTaskDelay(pdMS_TO_TICKS(1200));
    esp_restart();
    return ESP_OK;
}


/* Публичные API сериализуют доступ к состоянию OTA с writer task. */
esp_err_t ota_ws_probe(uint32_t image_size)
{
    if (!ota_ws_lock()) return ESP_ERR_NO_MEM;
    esp_err_t err = ota_ws_probe_locked(image_size);
    ota_ws_unlock();
    return err;
}

void ota_ws_abort(void)
{
    if (!ota_ws_lock()) {
        ESP_LOGE(TAG, "Cannot lock OTA state for abort");
        return;
    }
    ota_ws_abort_internal();
    ota_ws_unlock();
}

esp_err_t ota_ws_start(uint32_t transfer_id, uint32_t image_size,
                       uint32_t chunk_size, const char *sha256_hex,
                       const char *image_type, bool filesystem_only)
{
    if (!ota_ws_lock()) return ESP_ERR_NO_MEM;
    esp_err_t err = ota_ws_start_locked(transfer_id, image_size, chunk_size,
                                        sha256_hex, image_type, filesystem_only);
    ota_ws_unlock();
    return err;
}

esp_err_t ota_ws_receive_binary(const uint8_t *data, size_t len)
{
    if (!ota_ws_lock()) return ESP_ERR_NO_MEM;
    esp_err_t err = ota_ws_receive_binary_locked(data, len);
    ota_ws_unlock();
    return err;
}

esp_err_t ota_ws_finish(uint32_t transfer_id, uint32_t image_size,
                        const char *sha256_hex)
{
    if (!ota_ws_lock()) return ESP_ERR_NO_MEM;
    esp_err_t err = ota_ws_finish_locked(transfer_id, image_size, sha256_hex);
    ota_ws_unlock();
    return err;
}

bool ota_ws_is_active(void)
{
    if (!ota_ws_lock()) return false;
    bool active = ota_ws_is_active_locked();
    ota_ws_unlock();
    return active;
}

bool ota_ws_session_pending(void)
{
    if (!ota_ws_lock()) return false;
    bool pending = ota_ws_session_pending_locked();
    ota_ws_unlock();
    return pending;
}
