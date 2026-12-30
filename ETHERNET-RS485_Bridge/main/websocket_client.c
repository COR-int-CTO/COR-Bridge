





#include "websocket_client.h"
#include "esp_websocket_client.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include <stdlib.h>
#include "esp_heap_caps.h"
#include "esp_sntp.h"
#include "esp_https_ota.h"
#include "lwip/netdb.h"
#include "driver/uart.h"
#include "cJSON.h"


#include "websocket_events.h"
#include "nvs_settings.h"
#include "rs485_master.h"
#include "ws_server.h"
#include "gpio_manager.h"
#include "web_server.h"
#include "event_log.h"
#include "ota_pull.h"
#include "ota_ws.h"

 TickType_t last_ws_event_tick = 0; // последняя активность WebSocket

static const TickType_t WS_TIMEOUT_TICKS = pdMS_TO_TICKS(20000); // 20 секунд
// переменные для авторизации
 char ws_email[48];
 char ws_password[48];
 char ws_node_name[64];
 char ws_session_id[128] = {0};
 char ws_session_token[32] = {0};

static bool ws_reconnect_in_progress = false;
extern bool test_account_active;// из ws_server.c 
extern void ws_broadcast(const char *text);
extern httpd_handle_t server;

extern esp_err_t rs485_master_send(const uint8_t *data, size_t len);
// Встроенный сертификат (объявляется линковщиком)
extern const uint8_t ca_cert_pem_start[] asm("_binary_ca_cert_pem_start");
extern const uint8_t ca_cert_pem_end[]   asm("_binary_ca_cert_pem_end");

int hex_to_bytes(const char *in, uint8_t *out, int max_len);
void bytes_to_hex(const uint8_t *data, int len, char *out, int out_size);
void get_time_iso(char *buf, size_t len);


 esp_websocket_client_handle_t client = NULL;
static const char *TAG = "websocket_client";

/* Единая очередь исходящих сообщений облачного WebSocket. */
#define WS_TX_REALTIME_QUEUE_LENGTH 2
#define WS_TX_CONTROL_QUEUE_LENGTH 4
#define WS_TX_QUEUE_LENGTH 8
#define WS_TX_MAX_MESSAGE 6144
#define WS_TX_MAX_QUEUED_BYTES 8192
typedef enum {
    WS_TX_PRIORITY_NORMAL = 0,
    WS_TX_PRIORITY_CONTROL = 1,
    WS_TX_PRIORITY_REALTIME = 2
} ws_tx_priority_t;
#define WS_TX_TASK_STACK 4096
#define WS_TX_TASK_PRIORITY 6
typedef struct {
    char *payload;
    size_t length;
    uint32_t generation;
    SemaphoreHandle_t completion;
    esp_err_t result;
} ws_tx_item_t;
static QueueHandle_t s_ws_tx_realtime_queue;
static QueueHandle_t s_ws_tx_control_queue;
static QueueHandle_t s_ws_tx_queue;
static SemaphoreHandle_t s_client_mutex;
static SemaphoreHandle_t s_client_lifecycle_mutex;
static TaskHandle_t s_ws_tx_task;
static uint32_t s_client_generation = 1;
static portMUX_TYPE s_ws_generation_mux = portMUX_INITIALIZER_UNLOCKED;
static size_t s_ws_tx_queued_bytes;
static uint32_t websocket_tx_generation_get(void)
{
    uint32_t generation;
    portENTER_CRITICAL(&s_ws_generation_mux);
    generation = s_client_generation;
    portEXIT_CRITICAL(&s_ws_generation_mux);
    return generation;
}
static bool websocket_tx_reserve_bytes(size_t length)
{
    bool reserved = false;
    portENTER_CRITICAL(&s_ws_generation_mux);
    if (length <= WS_TX_MAX_QUEUED_BYTES - s_ws_tx_queued_bytes) {
        s_ws_tx_queued_bytes += length;
        reserved = true;
    }
    portEXIT_CRITICAL(&s_ws_generation_mux);
    return reserved;
}
static void websocket_tx_release_bytes(size_t length)
{
    portENTER_CRITICAL(&s_ws_generation_mux);
    if (length <= s_ws_tx_queued_bytes) s_ws_tx_queued_bytes -= length;
    else s_ws_tx_queued_bytes = 0;
    portEXIT_CRITICAL(&s_ws_generation_mux);
}
static void websocket_tx_generation_advance(void)
{
    portENTER_CRITICAL(&s_ws_generation_mux);
    ++s_client_generation;
    if (s_client_generation == 0) ++s_client_generation;
    portEXIT_CRITICAL(&s_ws_generation_mux);
}
static esp_err_t websocket_tx_init(void);
static bool websocket_tx_enqueue(const char *message, uint8_t priority, bool wait_result, bool take_ownership);
static void websocket_tx_task(void *arg);
static esp_err_t websocket_tx_init(void)
{
    if (s_ws_tx_queue && s_client_mutex && s_ws_tx_task) return ESP_OK;
    if (!s_client_mutex) s_client_mutex = xSemaphoreCreateMutex();
    if (!s_client_lifecycle_mutex) s_client_lifecycle_mutex = xSemaphoreCreateMutex();
    if (!s_ws_tx_realtime_queue)
        s_ws_tx_realtime_queue = xQueueCreate(WS_TX_REALTIME_QUEUE_LENGTH, sizeof(ws_tx_item_t *));
    if (!s_ws_tx_control_queue)
        s_ws_tx_control_queue = xQueueCreate(WS_TX_CONTROL_QUEUE_LENGTH, sizeof(ws_tx_item_t *));
    if (!s_ws_tx_queue)
        s_ws_tx_queue = xQueueCreate(WS_TX_QUEUE_LENGTH, sizeof(ws_tx_item_t *));
    if (!s_client_mutex || !s_client_lifecycle_mutex || !s_ws_tx_realtime_queue ||
        !s_ws_tx_control_queue || !s_ws_tx_queue) return ESP_ERR_NO_MEM;
    if (!s_ws_tx_task && xTaskCreate(websocket_tx_task, "ws_tx_task", WS_TX_TASK_STACK,
                                     NULL, WS_TX_TASK_PRIORITY, &s_ws_tx_task) != pdPASS)
        return ESP_ERR_NO_MEM;
    return ESP_OK;
}
static bool websocket_tx_enqueue(const char *message, uint8_t priority, bool wait_result, bool take_ownership)
{
    if (!message || message[0] == '\0') return false;
    size_t length = strlen(message);
    if (length > WS_TX_MAX_MESSAGE) {
        ESP_LOGE(TAG, "WS TX: сообщение слишком длинное (%u)", (unsigned)length);
        return false;
    }
    if (!websocket_tx_reserve_bytes(length)) {
        ESP_LOGW(TAG, "WS TX queued payload budget exceeded");
        return false;
    }
    if (websocket_tx_init() != ESP_OK) {
        websocket_tx_release_bytes(length);
        return false;
    }
    ws_tx_item_t *item = calloc(1, sizeof(*item));
    if (!item) {
        websocket_tx_release_bytes(length);
        return false;
    }
    if (take_ownership) {
        item->payload = (char *)message;
    } else {
        item->payload = malloc(length + 1);
        if (!item->payload) {
            free(item);
            websocket_tx_release_bytes(length);
            return false;
        }
        memcpy(item->payload, message, length + 1);
    }
    item->length = length;
    item->generation = websocket_tx_generation_get();

    /* После копирования payload сохраняем непрерывный блок для TLS-записи. */
    size_t largest_after_alloc = heap_caps_get_largest_free_block(
        MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);
    if (largest_after_alloc < 6000) {
        if (!take_ownership) free(item->payload);
        free(item);
        websocket_tx_release_bytes(length);
        ESP_LOGW(TAG, "WS TX enqueue deferred: largest block after allocation=%u",
                 (unsigned)largest_after_alloc);
        return false;
    }

    if (wait_result) {
        item->completion = xSemaphoreCreateBinary();
        if (!item->completion) {
            if (!take_ownership) free(item->payload);
            free(item);
            websocket_tx_release_bytes(length);
            return false;
        }
    }
    QueueHandle_t target_queue = (priority == WS_TX_PRIORITY_REALTIME) ? s_ws_tx_realtime_queue :
                                (priority == WS_TX_PRIORITY_CONTROL) ? s_ws_tx_control_queue : s_ws_tx_queue;
    if (xQueueSend(target_queue, &item, 0) != pdTRUE) {
        if (item->completion) vSemaphoreDelete(item->completion);
        if (!take_ownership) free(item->payload);
        free(item);
        websocket_tx_release_bytes(length);
        ESP_LOGW(TAG, "WS TX queue full (priority=%u); сообщение отклонено", priority);
        return false;
    }
    if (s_ws_tx_task) xTaskNotifyGive(s_ws_tx_task);
    if (!wait_result) return true;
    xSemaphoreTake(item->completion, portMAX_DELAY);
    esp_err_t result = item->result;
    vSemaphoreDelete(item->completion);
    free(item->payload); free(item);
    websocket_tx_release_bytes(length);
    return result == ESP_OK;
}
static void websocket_tx_process_item(ws_tx_item_t *item)
{
    if (!item) return;
    esp_err_t result = ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_client_mutex, portMAX_DELAY);
    if (item->generation == websocket_tx_generation_get() && client &&
        esp_websocket_client_is_connected(client)) {
        size_t largest = heap_caps_get_largest_free_block(
            MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);
        if (largest >= 6000) {
            int sent = esp_websocket_client_send_text(
                client, item->payload, (int)item->length, pdMS_TO_TICKS(10000));
            result = (sent == (int)item->length) ? ESP_OK : ESP_FAIL;
        } else {
            result = ESP_ERR_NO_MEM;
        }
    }
    xSemaphoreGive(s_client_mutex);
    if (result == ESP_OK) ESP_LOGI(TAG, "WS TX успешно: %u байт", (unsigned)item->length);
    else ESP_LOGW(TAG, "WS TX ошибка: %s", esp_err_to_name(result));
    if (item->completion) {
        item->result = result;
        xSemaphoreGive(item->completion);
    } else {
        size_t payload_length = item->length;
        free(item->payload);
        free(item);
        websocket_tx_release_bytes(payload_length);
    }
}
static void websocket_tx_task(void *arg)
{
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        unsigned control_burst = 0;
        for (;;) {
            ws_tx_item_t *item = NULL;
            BaseType_t received = pdFALSE;
            if (xQueueReceive(s_ws_tx_realtime_queue, &item, 0) == pdTRUE) {
                control_burst = 0; received = pdTRUE;
            } else if (control_burst < 4 &&
                       xQueueReceive(s_ws_tx_control_queue, &item, 0) == pdTRUE) {
                ++control_burst; received = pdTRUE;
            } else if (xQueueReceive(s_ws_tx_queue, &item, 0) == pdTRUE) {
                control_burst = 0; received = pdTRUE;
            } else if (xQueueReceive(s_ws_tx_control_queue, &item, 0) == pdTRUE) {
                ++control_burst; received = pdTRUE;
            }
            if (received != pdTRUE) break;
            websocket_tx_process_item(item);
        }
    }
}




volatile bool ws_connected = false;
static bool ws_reconnect_enabled = true;
static int reconnect_fail_count = 0;
static int reconnect_delay_sec = 5;        // начальная задержка 5 сек
static const int MAX_RECONNECT_DELAY_SEC = 120;   // максимум 2 минуты
static const int MAX_DNS_ERRORS = 10;               // после 10 DNS-ошибок отключаем реконнект

char cloud_status_msg[32] = "Idle";   // статус по умолчанию
char ws_rx_buf[512];
static int ws_rx_len = 0;

#define WS_OTA_FRAME_MAX (28 + 1024)
static uint8_t s_ws_ota_frame[WS_OTA_FRAME_MAX];
static bool s_ws_ota_frame_active = false;
static bool s_sntp_logged = false;

void websocket_reconnect_task(void *pvParameters);

void websocket_disable_reconnect(void)
{
    ws_reconnect_enabled = false;
    ws_reconnect_in_progress = false;
}

void websocket_enable_reconnect(void)
{
    ws_reconnect_enabled = true;
}

bool websocket_is_reconnect_enabled(void)
{
    return ws_reconnect_enabled;
}


static bool can_resolve_host(const char *url)
{
    if (url == NULL || url[0] == '\0') {
        ESP_LOGE(TAG, "DNS: empty WebSocket server URL");
        return false;
    }

    /* gethostbyname() принимает только hostname, не полный URL. */
    const char *authority = strstr(url, "://");
    authority = authority ? authority + 3 : url;

    size_t host_len = strcspn(authority, "/:?#");
    char hostname[128];

    if (host_len == 0 || host_len >= sizeof(hostname)) {
        ESP_LOGE(TAG, "DNS: invalid WebSocket server URL");
        return false;
    }

    memcpy(hostname, authority, host_len);
    hostname[host_len] = '\0';

    ESP_LOGI(TAG, "DNS: resolving WebSocket host '%s'", hostname);

    struct hostent *he = gethostbyname(hostname);
    if (he == NULL || he->h_addr_list == NULL || he->h_addr_list[0] == NULL) {
        ESP_LOGE(TAG, "DNS: hostname '%s' could not be resolved", hostname);
        return false;
    }

    ESP_LOGI(TAG, "DNS: hostname '%s' resolved successfully", hostname);
    return true;
}


void websocket_reconnect_task(void *pvParameters)
{
    const TickType_t base_delay_ticks = pdMS_TO_TICKS(5000); // для проверки флага

    for (;;)
    {
        if (!ws_reconnect_enabled) {
            vTaskDelay(base_delay_ticks);
            continue;
        }

        bool need_reconnect = false;
        if (!ws_connected) {
            need_reconnect = true;
        } else {
            TickType_t now = xTaskGetTickCount();
            if ((now - last_ws_event_tick) > WS_TIMEOUT_TICKS) {
                ESP_LOGW(TAG, "⚠️ No WS activity for 20 seconds, forcing reconnect");
                need_reconnect = true;
            }
        }

        if (need_reconnect && !ws_reconnect_in_progress) {
            ws_reconnect_in_progress = true;

            // Останавливаем и уничтожаем старый клиент, если есть
            websocket_client_stop();
            ws_connected = false;

            // Проверяем hostname, извлечённый из настроенного WebSocket URL.
            if (!can_resolve_host(sys.ws_server)) {
                ESP_LOGE(TAG, "❌ Cannot resolve host, postponing reconnect");
                reconnect_fail_count++;
                if (reconnect_fail_count >= MAX_DNS_ERRORS) {
                    ESP_LOGE(TAG, "Too many DNS errors, disabling reconnect");
                    websocket_disable_reconnect();
                    ws_reconnect_in_progress = false;
                    break;  // выходим из задачи (или можно просто ждать вечно)
                }
                // Увеличиваем задержку
                reconnect_delay_sec = (reconnect_delay_sec * 2 < MAX_RECONNECT_DELAY_SEC) ? reconnect_delay_sec * 2 : MAX_RECONNECT_DELAY_SEC;
                ESP_LOGI(TAG, "Next reconnect attempt in %d seconds", reconnect_delay_sec);
                vTaskDelay(pdMS_TO_TICKS(reconnect_delay_sec * 1000));
                ws_reconnect_in_progress = false;
                continue;
            }

            // Сброс счётчика ошибок при успешном резолвинге
            reconnect_fail_count = 0;

            const char *email_to_use = test_account_active ? ws_email : user_cfg.account_login;
            const char *pass_to_use  = test_account_active ? ws_password : user_cfg.account_password;
            const char *node_name_use  = test_account_active ? ws_node_name : user_cfg.node_name;
            const char *token = fs_session.session_token;

            esp_err_t ok = websocket_client_start(user_cfg.serial, email_to_use, token, pass_to_use, node_name_use);
            if (ok == ESP_OK) {
                ESP_LOGI(TAG, "Reconnect started");
                reconnect_delay_sec = 5; // сбрасываем задержку при успехе
            } else {
                ESP_LOGE(TAG, "Reconnect failed: %s", esp_err_to_name(ok));
                reconnect_fail_count++;
                // Увеличиваем задержку
                reconnect_delay_sec = (reconnect_delay_sec * 2 < MAX_RECONNECT_DELAY_SEC) ? reconnect_delay_sec * 2 : MAX_RECONNECT_DELAY_SEC;
                ESP_LOGI(TAG, "Next reconnect attempt in %d seconds", reconnect_delay_sec);
                vTaskDelay(pdMS_TO_TICKS(reconnect_delay_sec * 1000));
                ws_reconnect_in_progress = false;
                continue;
            }

            ws_reconnect_in_progress = false;
        }

        // Ждём перед следующей проверкой (но не блокируем надолго, чтобы отреагировать на изменения)
        vTaskDelay(pdMS_TO_TICKS(5000));
    }
}



static void websocket_event_handler(void *handler_args, esp_event_base_t base, int32_t event_id, void *event_data)
{
    esp_websocket_event_data_t *data = (esp_websocket_event_data_t *)event_data;

    switch (event_id)
    {
        case WEBSOCKET_EVENT_CONNECTED:
            ESP_LOGI(TAG, "✅ Connecting to WebSocket server...");
            evt_log(EVT_WS_CONNECTED, 0, 0);
            last_ws_event_tick = xTaskGetTickCount();
            websocket_tx_generation_advance();
            ws_connected = true;
            if (strlen(ws_email) > 0 &&
                ((strlen(ws_password) > 0) || strlen(ws_session_token) > 0)) {
                char auth_msg[320];
                snprintf(auth_msg, sizeof(auth_msg),
                         "{\"email\":\"%s\", \"token\":\"%s\", \"password\":\"%s\", \"node_name\":\"%s\"}",
                         ws_email, ws_session_token, ws_password, ws_node_name);
                if (websocket_client_send_priority(auth_msg) == ESP_OK)
                    ESP_LOGI(TAG, "📤 Auth message queued in realtime TX lane");
                else
                    ESP_LOGE(TAG, "Failed to queue WebSocket auth message");
            }
            ws_broadcast("{\"cloud_status\":\"Connecting...\"}");
            ws_reconnect_in_progress = false;
        break;


        case WEBSOCKET_EVENT_DISCONNECTED:
            ws_connected = false;
            websocket_tx_generation_advance();
            ESP_LOGW(TAG, "⚠️ WebSocket disconnected!");
            if (ota_ws_session_pending()) {
                ESP_LOGW(TAG, "Aborting interrupted WSS OTA and restoring LittleFS if needed");
                s_ws_ota_frame_active = false;
                ota_ws_abort();
                websocket_enable_reconnect();
            }
            evt_log(EVT_WS_DISCONNECTED, 0, 0);
            gpio_set_net_led(false);
            ws_broadcast("{\"cloud_status\":\"disconnected\"}");
        break;

        case WEBSOCKET_EVENT_ERROR:
            ws_connected = false;
            websocket_tx_generation_advance();
            ESP_LOGE(TAG, "❌ WebSocket error!");
            if (ota_ws_session_pending()) {
                ESP_LOGW(TAG, "Aborting WSS OTA after transport error");
                s_ws_ota_frame_active = false;
                ota_ws_abort();
                websocket_enable_reconnect();
            }
             /* reason передаём код ошибки из data->error_handle */
            uint8_t ws_err_code = 0;
            if (data) {
                ws_err_code = (uint8_t)(data->error_handle.esp_tls_last_esp_err & 0xFF);
            }
            evt_log(EVT_WS_ERROR, ws_err_code, 0);
            gpio_set_net_led(false);
            ws_broadcast("{\"cloud_status\":\"error\"}");
        break;

        case WEBSOCKET_EVENT_DATA:
            last_ws_event_tick = xTaskGetTickCount();
            evt_mark_ws_rx();   
            if (!data->data_ptr || data->data_len <= 0) return;

            // Binary frames are OTA data only while the new WSS transport is active.
            if (ota_ws_is_active() &&
                (data->op_code == 2 || s_ws_ota_frame_active)) {

                if (data->payload_len <= 0 ||
                    data->payload_len > WS_OTA_FRAME_MAX ||
                    data->payload_offset < 0 ||
                    data->payload_offset + data->data_len > data->payload_len) {
                    ESP_LOGE(TAG, "Invalid fragmented WSS OTA frame bounds");
                    s_ws_ota_frame_active = false;
                    ota_ws_abort();
                    websocket_enable_reconnect();
                    break;
                }

                if (data->op_code == 2) {
                    s_ws_ota_frame_active = true;
                    memset(s_ws_ota_frame, 0, sizeof(s_ws_ota_frame));
                }

                memcpy(s_ws_ota_frame + data->payload_offset,
                       data->data_ptr, data->data_len);

                if (data->fin) {
                    if (data->payload_offset + data->data_len != data->payload_len) {
                        ESP_LOGE(TAG,
                                 "Incomplete final WSS OTA fragment: opcode=%d fin=%d "
                                 "payload_len=%d offset=%d data_len=%d buffer_size=%d",
                                 data->op_code, data->fin, data->payload_len,
                                 data->payload_offset, data->data_len, 2048);
                        s_ws_ota_frame_active = false;
                        ota_ws_abort();
                        websocket_enable_reconnect();
                        break;
                    }

                    esp_err_t ota_err = ota_ws_receive_binary(
                        s_ws_ota_frame, (size_t)data->payload_len);
                    s_ws_ota_frame_active = false;
                    if (ota_err != ESP_OK) {
                        ESP_LOGE(TAG, "WSS OTA frame rejected: %s",
                                 esp_err_to_name(ota_err));
                        ota_ws_abort();
                        websocket_enable_reconnect();
                    }
                }
                break;
            }

            if (data->op_code == 2) {
                evt_mark_heartbeat();
                ESP_LOGI(TAG, "Binary/heartbeat received outside OTA, len=%d", data->data_len);
                break;
            }

            if (data->op_code == 1) {
                // Текстовый пакет — собираем буфер на случай фрагментации
                if (ws_rx_len + data->data_len < sizeof(ws_rx_buf) - 1) {
                    memcpy(ws_rx_buf + ws_rx_len, data->data_ptr, data->data_len);
                    ws_rx_len += data->data_len;
                    ws_rx_buf[ws_rx_len] = 0;
                } else {
                    ESP_LOGW(TAG, "⚠️ WS buffer overflow, discarding data");
                    ws_rx_len = 0;
                    ws_rx_buf[0] = 0;
                    break;
                }

                // Если пакет ещё фрагментирован, ждём следующую часть
                if (!data->fin) return;

                // ─────── Обработка собранного текста ───────
                ESP_LOGI(TAG, "📝 WS Text: %s", ws_rx_buf);

                 if (strcmp(ws_rx_buf, "ping") == 0) {
                    evt_mark_heartbeat();
                    ESP_LOGI(TAG, "Ping received → sending Pong");

                    if (ws_connected) {
                        (void)websocket_client_send_priority("pong");
                    }

                    // очищаем буфер и ВЫХОДИМ (важно!)
                    ws_rx_len = 0;
                    ws_rx_buf[0] = 0;
                    return;
                }

                log_heap_full("BEFORE websocket_process_message");
                websocket_process_message(ws_rx_buf);
                vTaskDelay(pdMS_TO_TICKS(50));
                log_heap_full("AFTER websocket_process_message");
                // Очистка буфера
                ws_rx_len = 0;
                ws_rx_buf[0] = 0;
            }
        break;  

    }
}




esp_err_t websocket_client_start(const char *session_id, const char *email,
                                   const char *session_token, const char *password,
                                   const char *node_name)
{
    esp_err_t tx_init_err = websocket_tx_init();
    if (tx_init_err != ESP_OK) return tx_init_err;

    xSemaphoreTake(s_client_lifecycle_mutex, portMAX_DELAY);
    xSemaphoreTake(s_client_mutex, portMAX_DELAY);
    if (client) {
        ESP_LOGW(TAG, "WebSocket client already started");
        xSemaphoreGive(s_client_mutex);
        xSemaphoreGive(s_client_lifecycle_mutex);
        return ESP_OK;
    }
    websocket_tx_generation_advance();

    strlcpy(ws_email, email, sizeof(ws_email));
    strlcpy(ws_password, password, sizeof(ws_password));
    strlcpy(ws_node_name, node_name, sizeof(ws_node_name));
    strlcpy(ws_session_id, session_id, sizeof(ws_session_id));
    strlcpy(ws_session_token, session_token, sizeof(ws_session_token));

    char uri[384];
    snprintf(uri, sizeof(uri), "%s%s", sys.ws_server, session_id);

    esp_websocket_client_config_t websocket_cfg = {
        .uri = uri,
        .cert_pem = (const char *)ca_cert_pem_start,
        .reconnect_timeout_ms = 90000,
        .network_timeout_ms = 10000,
        /* OTA frame = 28-byte protocol header + 1024-byte payload. */
        .buffer_size = 2048,
        .skip_cert_common_name_check = true,
        .task_stack = 7168,
    };

    client = esp_websocket_client_init(&websocket_cfg);
    if (!client) {
        ESP_LOGE(TAG, "Failed to create WebSocket client");
        xSemaphoreGive(s_client_mutex);
        xSemaphoreGive(s_client_lifecycle_mutex);
        return ESP_FAIL;
    }

    ESP_ERROR_CHECK(
        esp_websocket_register_events(client, WEBSOCKET_EVENT_ANY, websocket_event_handler, NULL)
    );

    esp_websocket_client_handle_t started_client = client;
    esp_err_t err = esp_websocket_client_start(started_client);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start WebSocket client: %s", esp_err_to_name(err));
        client = NULL;
        ws_connected = false;
        xSemaphoreGive(s_client_mutex);
        esp_websocket_client_destroy(started_client);
        xSemaphoreGive(s_client_lifecycle_mutex);
        return err;
    }

    ESP_LOGI(TAG, "🚀 WebSocket client started: %s", uri);
    xSemaphoreGive(s_client_mutex);
    xSemaphoreGive(s_client_lifecycle_mutex);
    return ESP_OK;
}


esp_err_t websocket_client_send(const char *message)
{
    /* Неблокирующая постановка в очередь: безопасно из WS event callback. */
    if (!ws_connected) return ESP_ERR_INVALID_STATE;
    return websocket_tx_enqueue(message, WS_TX_PRIORITY_NORMAL, false, false) ? ESP_OK : ESP_FAIL;
}
esp_err_t websocket_client_send_priority(const char *message)
{
    if (!ws_connected) return ESP_ERR_INVALID_STATE;
    return websocket_tx_enqueue(message, WS_TX_PRIORITY_REALTIME, false, false) ? ESP_OK : ESP_FAIL;
}
bool websocket_client_send_wait(const char *message)
{
    if (!ws_connected) return false;
    return websocket_tx_enqueue(message, WS_TX_PRIORITY_CONTROL, true, false);
}
void websocket_client_stop(void)
{
    if (!s_client_mutex || !s_client_lifecycle_mutex) return;

    xSemaphoreTake(s_client_lifecycle_mutex, portMAX_DELAY);
    xSemaphoreTake(s_client_mutex, portMAX_DELAY);

    esp_websocket_client_handle_t stopped_client = client;
    client = NULL;
    websocket_tx_generation_advance();
    ws_connected = false;
    gpio_set_net_led(false);

    xSemaphoreGive(s_client_mutex);

    if (stopped_client) {
        /* Не держим TX mutex во время stop/destroy: event callback не должен
           образовать цикл ожидания с очередью отправки. */
        esp_websocket_client_stop(stopped_client);
        esp_websocket_client_destroy(stopped_client);
        ESP_LOGI(TAG, "WebSocket client stopped");
    }

    xSemaphoreGive(s_client_lifecycle_mutex);
}

static void sntp_sync_cb(struct timeval *tv)
{
    if (s_sntp_logged) return;
    s_sntp_logged = true;
    evt_log(EVT_SNTP_SYNCED, 0, 0);
    ESP_LOGI("SNTP", "Time synced (cb): epoch=%lu", (unsigned long)tv->tv_sec);
}

void initialize_sntp(void)
{
    ESP_LOGI("SNTP", "Init SNTP");
    esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "pool.ntp.org");
    esp_sntp_set_time_sync_notification_cb(sntp_sync_cb);   
    esp_sntp_init();

    time_t now;
    struct tm timeinfo = { 0 };
    const int max_wait_sec = 30;

    for (int i = 0; i < max_wait_sec; i++) {
        time(&now);
        localtime_r(&now, &timeinfo);
        if (timeinfo.tm_year >= (2020 - 1900)) {
            ESP_LOGI("TIME", "✅ SNTP synced: %s", asctime(&timeinfo));

            if (!s_sntp_logged) {                           
                s_sntp_logged = true;
                evt_log(EVT_SNTP_SYNCED, 0, 0);
            }
            return;
        }
        ESP_LOGI("SNTP", "Waiting for time... (%d/%d)", i + 1, max_wait_sec);
        vTaskDelay(pdMS_TO_TICKS(2000));
    }

    ESP_LOGW("TIME", "❌ SNTP sync timeout, continuing with default time");
}

int hex_to_bytes(const char *in, uint8_t *out, int max_len)
{
    int len = strlen(in);
    if (len % 2 != 0) return -1;

    int out_len = len / 2;
    if (out_len > max_len) return -1;

    for (int i = 0; i < out_len; i++) {
        sscanf(in + 2*i, "%2hhx", &out[i]);
    }
    return out_len;
}



void bytes_to_hex(const uint8_t *data, int len, char *out, int out_size)
{
    static const char hex_digits[] = "0123456789ABCDEF";

    if (!out || out_size <= 0) {
        return;
    }

    out[0] = '\0';

    if (!data || len <= 0) {
        return;
    }

    /*
     * Always reserve one byte for the terminating NUL and never emit
     * a partial byte if the destination buffer is too small.
     */
    const int max_bytes = (out_size - 1) / 2;
    const int bytes_to_encode = (len < max_bytes) ? len : max_bytes;

    for (int i = 0; i < bytes_to_encode; ++i) {
        out[i * 2]     = hex_digits[(data[i] >> 4) & 0x0F];
        out[i * 2 + 1] = hex_digits[data[i] & 0x0F];
    }

    out[bytes_to_encode * 2] = '\0';
}



bool websocket_send_text(const char *msg)
{
    if (!ws_connected) {
        ESP_LOGW(TAG, "⚠️ WebSocket not connected, message not queued");
        return false;
    }
    /* TLS-запись требует непрерывный внутренний блок; оставляем запас. */
    size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);
    if (largest < 6000) {
        ESP_LOGW(TAG, "skip WS send: largest=%u < 6000", (unsigned)largest);
        return false;
    }
    return websocket_client_send(msg) == ESP_OK;
}

bool websocket_send_text_owned(char *msg)
{
    if (!msg || !ws_connected) return false;
    size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);
    if (largest < 6000) {
        ESP_LOGW(TAG, "skip owned WS send: largest=%u < 6000", (unsigned)largest);
        return false;
    }
    return websocket_tx_enqueue(msg, WS_TX_PRIORITY_NORMAL, false, true);
}


void websocket_restart(const char *email, const char *session_token, const char *password, const char *node_name)
{
    ESP_LOGW(TAG, "🔄 Restarting WebSocket client with new credentials...");

     ws_reconnect_in_progress = true;
    // Обновляем глобальные переменные
    strncpy(ws_email, email, sizeof(ws_email)-1);
    strncpy(ws_session_token, session_token, sizeof(ws_session_token)-1);
    strncpy(ws_password, password, sizeof(ws_password)-1);
    strncpy(ws_node_name, node_name, sizeof(ws_node_name)-1);

    // Останавливаем клиент, если запущен
    websocket_client_stop();
    ws_connected = false;
    

    // Стартуем заново
    esp_err_t ok = websocket_client_start(user_cfg.serial, ws_email, ws_session_token, ws_password, user_cfg.node_name);

    if (ok == ESP_OK) {
        ESP_LOGI(TAG, "✅ WebSocket restarted successfully");
    } else {
        ESP_LOGE(TAG, "❌ WebSocket restart failed: %s", esp_err_to_name(ok));
    }
}

bool cloud_is_authenticated(void)
{
    return (strcmp(cloud_status_msg, "authenticated") == 0 );
}

void get_time_iso(char *buf, size_t len)
{
    time_t now;
    struct tm timeinfo;

    time(&now);
    localtime_r(&now, &timeinfo);

    strftime(buf, len, "%Y-%m-%dT%H:%M:%S", &timeinfo);
}