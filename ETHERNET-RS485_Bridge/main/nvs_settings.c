


#include "nvs_settings.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_log.h"
#include <string.h>
#include <stdio.h>
#include "esp_mac.h"
#include "esp_efuse.h"
#include "esp_chip_info.h" 

#include "driver/uart.h"

#ifndef BUILD_NUMBER
#define BUILD_NUMBER 0
#endif

#ifndef BUILD_DATE
#define BUILD_DATE "unknown"
#endif


static const char *TAG = "NVS_SETTINGS";
static const char *NAMESPACE = "app_config";

/* Формирует 32-символьный hex-идентификатор.
 * - ESP32-S2/S3/C3/C6: настоящий 128-bit OPTIONAL_UNIQUE_ID из eFuse
 * - ESP32 original:    MAC(6) + checksum(1) + chip_rev(1) + hash-fill(8)
 *                      (уникален, т.к. MAC уникален, но не криптостойкий) */
static void read_chip_unique_id_hex(char *out, size_t out_size)
{
    if (out_size < 33) { if (out_size) out[0] = '\0'; return; }
    out[0] = '\0';

    uint8_t uid[16] = {0};
    bool have_uid = false;

#if defined(ESP_EFUSE_OPTIONAL_UNIQUE_ID)
    esp_err_t err = esp_efuse_read_field_blob(
        ESP_EFUSE_OPTIONAL_UNIQUE_ID, uid, sizeof(uid) * 8);
    if (err == ESP_OK) {
        for (size_t i = 0; i < sizeof(uid); i++) {
            if (uid[i] != 0x00 && uid[i] != 0xFF) { have_uid = true; break; }
        }
    }
    if (!have_uid)
        ESP_LOGW(TAG, "OPTIONAL_UNIQUE_ID not programmed, using MAC-derived");
#else
    ESP_LOGW(TAG, "OPTIONAL_UNIQUE_ID not available on this chip, using MAC-derived");
#endif

    if (!have_uid) {
        /* Fallback: детерминированный 16-байтный ID из MAC + ревизии */
        uint8_t mac[6];
        esp_efuse_mac_get_default(mac);

        memcpy(uid, mac, 6);
        uid[6] = mac[0] ^ mac[1] ^ mac[2] ^ mac[3] ^ mac[4] ^ mac[5];

        esp_chip_info_t chip;
        esp_chip_info(&chip);
        uid[7] = (uint8_t)(chip.revision & 0xFF);

        for (int i = 8; i < 16; i++) {
            uid[i] = (uint8_t)(mac[i % 6] ^ (uint8_t)(i * 0x1B));
        }
    }

    for (size_t i = 0; i < sizeof(uid) && (i * 2 + 2) < out_size; i++)
        snprintf(&out[i * 2], 3, "%02X", uid[i]);
    out[32] = '\0';

    ESP_LOGI(TAG, "Chip unique ID: %s", out);
}

void generate_device_serial(char *serial, size_t size)
{
    uint8_t mac[6];
    esp_efuse_mac_get_default(mac);
    snprintf(serial, size, "COR-%02X%02X%02X%02X%02X%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}



esp_err_t nvs_settings_init(void) {
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS flash needs erase, erasing...");
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    return ret;
}


// =======================================================
// ========== Настройки по умолчанию ======================
// =======================================================

static void set_default_user_settings(user_settings_t *s) {

      uint8_t mac[6];
    esp_efuse_mac_get_default(mac); 
    memset(s, 0, sizeof(*s));
    s->version = USER_SETTINGS_VERSION;
    strcpy(s->login, "admin");
    strcpy(s->password, "admin");
    snprintf(s->node_name, sizeof(s->node_name), "COR-Agent-%02X%02X%02X%02X%02X%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    strcpy(s->account_login, "");
    strcpy(s->account_password, "");
    strcpy(s->language, "RU");
    generate_device_serial(s->serial, sizeof(s->serial));
}



static void set_default_network_settings(network_settings_t *s) {
    
    memset(s, 0, sizeof(*s));
    s->version = NETWORK_SETTINGS_VERSION;
    strcpy(s->ip, "192.168.1.100");
    strcpy(s->gateway, "192.168.1.1");
    strcpy(s->mask, "255.255.255.0");
    strcpy(s->dns, "8.8.8.8");
    s->dhcp_enabled = true;

    strcpy(s->wifi_ip, "_._._._");
    strcpy(s->wifi_gateway, "_._._._"); 
    strcpy(s->wifi_mask, "_._._._");
    strcpy(s->wifi_dns, "_._._._");
    s->wifi_dhcp_enabled = true;    
    s->port =80;
}

static void set_default_wifi_settings(wifi_settings_t *s) {
    uint8_t mac[6];
    esp_efuse_mac_get_default(mac); 

    memset(s, 0, sizeof(*s));
    snprintf(s->ap_ssid, sizeof(s->ap_ssid), "COR-Bridge-%02X%02X%02X%02X%02X%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    strcpy(s->ap_password, "12345678");
    strcpy(s->sta_ssid, "");
    strcpy(s->sta_password, "");
    s->mode = WIFI_MODE_APSTA;
}   

static void set_default_system_settings(system_settings_t *s) {
    memset(s, 0, sizeof(*s));
    s->version = SYSTEM_SETTINGS_VERSION;
    s->refresh_interval = 1000;
    s->log_level = 2;
    s->debug_mode = false;
    s->build_number = BUILD_NUMBER;
    strncpy(s->build_date, BUILD_DATE, sizeof(s->build_date)-1);
    strncpy(s->ws_server, "wss://dev.monitoring.cor-int.com/dev-modbus/devices?session_id=", sizeof(s->ws_server)-1);
    strncpy(s->ws_server_2, "wss://monitoring.cor-int.com/dev-modbus/devices?session_id=", sizeof(s->ws_server_2)-1);
}


static void set_default_uart_settings(uart_settings_t *s) {
    memset(s, 0, sizeof(*s));
    s->baud_rate    = 9600;
    s->data_bits    = UART_DATA_8_BITS;      // вместо 8
    s->stop_bits    = UART_STOP_BITS_1;      // вместо 1
    s->parity       = UART_PARITY_DISABLE;   // вместо 'N'
    s->flow_control = false;
    s->rs485_mode   = true;                  // RS485 по умолчанию  
}

static void set_default_session_settings(fs_session_t *s) {
    memset(s, 0, sizeof(*s));
    memset(s->session_token, 0, sizeof(s->session_token));
    s->expires = 0;
    s->device_model_id = MODEL_ID;
    read_chip_unique_id_hex(s->secret_key, sizeof(s->secret_key));
}


// ========= универсальная функция =========
static esp_err_t nvs_save_blob(const char *key, const void *data, size_t size) {
    nvs_handle_t handle;
    esp_err_t err = nvs_open(NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) return err;

    err = nvs_set_blob(handle, key, data, size);
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    return err;
}


static esp_err_t nvs_load_blob(const char *key, void *data, size_t size)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(NAMESPACE,NVS_READONLY,&handle);

    if (err != ESP_OK)return err;

    // Узнаём размер blob
    size_t stored_size = 0;

    err = nvs_get_blob(handle,key,NULL,&stored_size);

    if (err != ESP_OK)
    {
        nvs_close(handle);
        return err;
    }

    // Защита
    if (stored_size == 0 || stored_size > 4096)
    {
        nvs_close(handle);
        return ESP_ERR_INVALID_SIZE;
    }

    // Выделяем память
    uint8_t *temp = malloc(stored_size);

    if (temp == NULL)
    {
        nvs_close(handle);
        return ESP_ERR_NO_MEM;
    }

    // Обнуляем буфер
    memset(temp, 0, stored_size);

    // Читаем blob
    size_t read_size = stored_size;
    err = nvs_get_blob(handle,key,temp,&read_size);
    nvs_close(handle);

    if (err != ESP_OK)
    {
        free(temp);
        return err;
    }

    // Копируем только существующие данные
    memcpy(data,temp,(stored_size < size) ? stored_size : size);

    // Освобождаем память
    free(temp);
    return ESP_OK;
}

static esp_err_t nvs_clear_key(const char *key) {
    nvs_handle_t handle;
    esp_err_t err = nvs_open(NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) return err;

    nvs_erase_key(handle, key);
    err = nvs_commit(handle);
    nvs_close(handle);
    return err;
}

// ========= Пользовательские настройки =========

esp_err_t nvs_save_user_settings(const user_settings_t *settings) {
    return nvs_save_blob("user", settings, sizeof(user_settings_t));
}

esp_err_t nvs_load_user_settings(user_settings_t *settings) {
    esp_err_t err = nvs_load_blob("user", settings, sizeof(user_settings_t));
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGW(TAG, "No user settings found, loading defaults");
        set_default_user_settings(settings);
        nvs_save_user_settings(settings);
        return ESP_OK;
    }
    return err;
}

esp_err_t nvs_clear_user_settings(void) {
    return nvs_clear_key("user");
}

// ========= Сетевые настройки =========

esp_err_t nvs_save_network_settings(const network_settings_t *settings) {
    return nvs_save_blob("network", settings, sizeof(network_settings_t));
}

esp_err_t nvs_load_network_settings(network_settings_t *settings) {
    esp_err_t err = nvs_load_blob("network", settings, sizeof(network_settings_t));
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGW(TAG, "No network settings found, loading defaults");
        set_default_network_settings(settings);
        nvs_save_network_settings(settings);
        return ESP_OK;
    }
    return err;
}

esp_err_t nvs_clear_network_settings(void) {
    return nvs_clear_key("network");
}

// ========= Системные настройки =========

esp_err_t nvs_save_system_settings(const system_settings_t *settings) {
    return nvs_save_blob("system", settings, sizeof(system_settings_t));
}

esp_err_t nvs_load_system_settings(system_settings_t *settings) {
    esp_err_t err = nvs_load_blob("system", settings, sizeof(system_settings_t));
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGW(TAG, "No system settings found, loading defaults");
        set_default_system_settings(settings);
        nvs_save_system_settings(settings);
        return ESP_OK;
    }
    return err;
}

esp_err_t nvs_clear_system_settings(void) {
    return nvs_clear_key("system");
}

// ========= Сессионные настройки =========
esp_err_t nvs_save_session_settings(const fs_session_t *settings) {
    return nvs_save_blob("fs_session", settings, sizeof(fs_session_t));
}


/*
esp_err_t nvs_load_session_settings(fs_session_t *settings)
{
    if (settings == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    // nvs_load_blob() копирует только фактически сохранённый размер.
    // Предварительное обнуление корректно обрабатывает и более короткие старые blob.
    memset(settings, 0, sizeof(*settings));

    esp_err_t err = nvs_load_blob("fs_session", settings, sizeof(*settings));

    if (err == ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGW(TAG, "No session settings found, loading defaults");
        set_default_session_settings(settings);

        err = nvs_save_session_settings(settings);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to save default session settings: %s",
                     esp_err_to_name(err));
        }
        return err;
    }

    if (err != ESP_OK) {
        return err;
    }

    bool changed = false;

    // Восстанавливаем secret_key только если он отсутствует.
    if (settings->secret_key[0] == '\\0') {
        ESP_LOGW(TAG, "secret_key empty in NVS — migrating from chip UID");
        read_chip_unique_id_hex(settings->secret_key, sizeof(settings->secret_key));
        changed = true;
    }

    // MODEL_ID задаётся прошивкой; синхронизируем только это поле.
    // session_token, expires и непустой secret_key остаются без изменений.
    if (settings->device_model_id != MODEL_ID) {
        ESP_LOGW(TAG, "device_model_id update: %lu -> %u",
                 (unsigned long)settings->device_model_id,
                 (unsigned)MODEL_ID);
        settings->device_model_id = MODEL_ID;
        changed = true;
    }

    // Одна запись в NVS только при реальном изменении данных.
    if (changed) {
        err = nvs_save_session_settings(settings);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to save migrated session settings: %s",
                     esp_err_to_name(err));
            return err;
        }
    }

    return ESP_OK;
}


esp_err_t nvs_clear_session_settings(void) {
    return nvs_clear_key("fs_session");
}

// ========= UART настройки =========

esp_err_t nvs_save_uart_settings(const uart_settings_t *settings) {
    return nvs_save_blob("uart", settings, sizeof(uart_settings_t));
}

esp_err_t nvs_load_uart_settings(uart_settings_t *settings) {
    esp_err_t err = nvs_load_blob("uart", settings, sizeof(uart_settings_t));
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGW(TAG, "No UART settings found, loading defaults");
        set_default_uart_settings(settings);
        nvs_save_uart_settings(settings);
        return ESP_OK;
    }

    // Простая защита от мусора в NVS (если baud_rate нереальный — считаем структуру битой)
    if (settings->baud_rate < 300 || settings->baud_rate > 2000000) {
        ESP_LOGW(TAG, "UART settings corrupted, resetting to defaults");
        set_default_uart_settings(settings);
        nvs_save_uart_settings(settings);
        return ESP_OK;
    }

    return err;
}

esp_err_t nvs_clear_uart_settings(void) {
    return nvs_clear_key("uart");
}


// ========= WiFi настройки =========

esp_err_t nvs_save_wifi_settings(const wifi_settings_t *settings) {
    return nvs_save_blob("wifi", settings, sizeof(wifi_settings_t));
}
esp_err_t nvs_load_wifi_settings(wifi_settings_t *settings) {
    esp_err_t err = nvs_load_blob("wifi", settings, sizeof(wifi_settings_t));
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGW(TAG, "No WiFi settings found, loading defaults");
        set_default_wifi_settings(settings);
        nvs_save_wifi_settings(settings);
        return ESP_OK;
    }
    return err;
}
esp_err_t nvs_clear_wifi_settings(void) {
    return nvs_clear_key("wifi");
}


// ========= FS сессия =========
esp_err_t nvs_save_fs_session(const fs_session_t *s)
{
    nvs_handle_t h;
    ESP_ERROR_CHECK(nvs_open("ota", NVS_READWRITE, &h));
    ESP_ERROR_CHECK(nvs_set_blob(h, "fs_session", s, sizeof(*s)));
    ESP_ERROR_CHECK(nvs_commit(h));
    nvs_close(h);
    return ESP_OK;
}

esp_err_t nvs_load_fs_session(fs_session_t *s)
{
    size_t len = sizeof(*s);
    nvs_handle_t h;
    esp_err_t err = nvs_open("ota", NVS_READONLY, &h);
    if (err != ESP_OK) return err;
    err = nvs_get_blob(h, "fs_session", s, &len);
    nvs_close(h);
    return err;
}




void nvs_factory_reset(void)
{
    ESP_LOGW(TAG, "Applying factory default settings");

    user_settings_t user;
    network_settings_t net;
    wifi_settings_t wifi;
    system_settings_t sys;
    uart_settings_t uart;
    fs_session_t session;

    set_default_user_settings(&user);
    set_default_network_settings(&net);
    set_default_wifi_settings(&wifi);
    set_default_system_settings(&sys);
    set_default_uart_settings(&uart);
    set_default_session_settings(&session);

    ESP_ERROR_CHECK(nvs_save_user_settings(&user));
    ESP_ERROR_CHECK(nvs_save_network_settings(&net));
    ESP_ERROR_CHECK(nvs_save_wifi_settings(&wifi));
    ESP_ERROR_CHECK(nvs_save_system_settings(&sys));
    ESP_ERROR_CHECK(nvs_save_uart_settings(&uart));
    ESP_ERROR_CHECK(nvs_save_session_settings(&session));
    ESP_LOGW(TAG, "Factory defaults applied successfully");
}





void system_update_build_info(void)
{
    if (sys.build_number == BUILD_NUMBER &&
        strcmp(sys.build_date, BUILD_DATE) == 0) {
        // Прошивка та же — ничего не делаем
        return;
    }

    ESP_LOGW("SYS", "New firmware detected");
    ESP_LOGW("SYS", "Old build: %d (%s)", sys.build_number, sys.build_date);
    ESP_LOGW("SYS", "New build: %d (%s)", BUILD_NUMBER, BUILD_DATE);

    sys.build_number = BUILD_NUMBER;
    strncpy(sys.build_date, BUILD_DATE, sizeof(sys.build_date) - 1);
    sys.build_date[sizeof(sys.build_date) - 1] = 0;

    esp_err_t err = nvs_save_system_settings(&sys);
    if (err != ESP_OK) {
        ESP_LOGE("SYS", "Failed to save system settings: %s",
                 esp_err_to_name(err));
    }
}