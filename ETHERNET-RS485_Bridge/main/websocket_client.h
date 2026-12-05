



#pragma once
#include "esp_err.h"
#include <stdbool.h>

extern volatile bool ws_connected;          // видимость флага
extern char ws_status_msg[128];    // видимость строки состояния

void initialize_sntp(void);

//static void websocket_send_task(void *pvParameters);

void websocket_reconnect_task(void *pvParameters);

esp_err_t websocket_client_start(const char *session_id, const char *email,const char *session_token, const char *password , const char *node_name );
void websocket_restart(const char *email, const char *session_token, const char *password , const char *node_name );

// Асинхронные API возвращают успех постановки сообщения в соответствующую очередь.
esp_err_t websocket_client_send(const char *message);
esp_err_t websocket_client_send_priority(const char *message);
// Синхронный API возвращает true только после успешной записи всего сообщения в WS transport.
bool websocket_client_send_wait(const char *message);

// Остановка клиента
void websocket_client_stop(void);
void get_time_iso(char *buf, size_t len);
/* true означает, что сообщение принято TX Manager, а не подтверждение доставки сервером. */
bool websocket_send_text(const char *msg);
/* При успехе владение msg переходит TX Manager; при отказе остаётся у вызывающего. */
bool websocket_send_text_owned(char *msg);
void bytes_to_hex(const uint8_t *data, int len, char *out, int out_size);
int hex_to_bytes(const char *in, uint8_t *out, int max_len);
void websocket_disable_reconnect(void);
void websocket_enable_reconnect(void);
bool cloud_is_authenticated(void);
bool websocket_is_reconnect_enabled(void);

