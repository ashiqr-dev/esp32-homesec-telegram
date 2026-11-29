#include "telegram_client.h"

#include "esp_crt_bundle.h"
#include "esp_err.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_tls.h"

#include "json_parser.h"
#include "sdkconfig.h"

#include <sys/param.h>

#define APP_BOT_TOKEN CONFIG_APP_TELEGRAM_BOT_TOKEN

#define MAX_HTTP_OUTPUT_BUFFER 2048
#define MAX_USERNAME           32
#define MAX_MESSAGE            1024

#define TIMEOUT_SECS 45

static const char *TAG = "telegram_client";

extern const char telegram_root_cert_pem[] asm("_binary_telegram_root_cert_pem_start");

typedef struct {
    uint32_t update_id;
    char username[MAX_USERNAME + 1];
} bot_t;
bot_t bot;

bot_t bot = {
    .update_id = 0,
    .username = "",
};

typedef struct {
    char username[MAX_USERNAME + 1];
    char message[MAX_MESSAGE + 1];
} update_t;
update_t update;

update_t update = {
    .username = "",
    .message = "",
};

static esp_http_client_handle_t client = NULL;
static char local_response_buffer[MAX_HTTP_OUTPUT_BUFFER + 1U] = {0};

static esp_err_t json_parse_getme(char *resp_buf);
static esp_err_t json_parse_getupdates(char *resp_buf, size_t len);

static esp_err_t http_event_handler(esp_http_client_event_t *evt)
{
    static int output_len; // Stores the number of bytes already read
    switch (evt->event_id) {
    case HTTP_EVENT_ERROR:
        ESP_LOGD(TAG, "HTTP_EVENT_ERROR");
        break;
    case HTTP_EVENT_ON_CONNECTED:
        ESP_LOGD(TAG, "HTTP_EVENT_ON_CONNECTED");
        break;
    case HTTP_EVENT_HEADER_SENT:
        ESP_LOGD(TAG, "HTTP_EVENT_ON_CONNECTED");
        break;
    case HTTP_EVENT_ON_HEADERS_COMPLETE:
        ESP_LOGD(TAG, "HTTP_EVENT_ON_HEADERS_COMPLETE");
        break;
    case HTTP_EVENT_ON_DATA:
        ESP_LOGD(TAG, "HTTP_EVENT_ON_DATA, len=%d", evt->data_len);
        // Clean the buffer in case of a new request
        if (output_len == 0 && evt->user_data) {
            memset(evt->user_data, 0, MAX_HTTP_OUTPUT_BUFFER);
        }

        if (!esp_http_client_is_chunked_response(evt->client)) {
            // If user_data buffer is configured, copy the response into the buffer
            int copy_len = 0;
            if (evt->user_data) {
                // The last byte in evt->user_data is kept for the NULL character in case of
                // out-of-bound access.

                // If incoming data exceeds remaining buffer space, fill the available space
                // completely.
                // todo: test with data_len of exactly 2048 characters, could cause buffer overflow
                copy_len = MIN(evt->data_len, (MAX_HTTP_OUTPUT_BUFFER - output_len));
                if (copy_len > 0) {
                    memcpy(evt->user_data + output_len, evt->data, (size_t)copy_len);
                }
            } else {
                ESP_LOGE(TAG, "No HTTP output buffer configured!");
                return ESP_FAIL;
            }
            output_len += copy_len;
        }

        break;

    case HTTP_EVENT_ON_FINISH:
        ESP_LOGD(TAG, "HTTP_EVENT_ON_FINISH");
        output_len = 0;
        break;

    case HTTP_EVENT_DISCONNECTED:
        ESP_LOGD(TAG, "HTTP_EVENT_DISCONNECTED");
        int mbedtls_err = 0;
        esp_err_t err =
            esp_tls_get_and_clear_last_error((esp_tls_error_handle_t)evt->data, &mbedtls_err, NULL);
        if (err != ESP_OK) {
            ESP_LOGI(TAG, "Last esp err code: 0x%x", err);
            ESP_LOGI(TAG, "Last mbedtls failure: 0x%x", mbedtls_err);
        }
        output_len = 0;
        break;
    case HTTP_EVENT_REDIRECT:
        ESP_LOGD(TAG, "HTTP_EVENT_REDIRECT");
        esp_http_client_set_redirection(evt->client);
        break;
    default:
        break;
    }
    return ESP_OK;
}

esp_err_t telegram_init(void)
{
    esp_http_client_config_t config = {
        .url = "http://localhost", // Placeholder until a URL is set.
        .method = HTTP_METHOD_GET,
        .event_handler = http_event_handler,
        .user_data = local_response_buffer,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .cert_pem = telegram_root_cert_pem,
        .timeout_ms = TIMEOUT_SECS * 1000,

        .keep_alive_enable = true,
        .keep_alive_idle = 10,
        .keep_alive_interval = 5,
        .keep_alive_count = 3,
    };

    client = esp_http_client_init(&config);
    if (client == NULL) {
        return ESP_FAIL;
    }
    return ESP_OK;
}

// ------------------------------ /getMe ---------------------------------
esp_err_t telegram_getme(void)
{
    esp_http_client_set_url(client, "https://api.telegram.org/bot" APP_BOT_TOKEN "/getMe");

    ESP_LOGD(TAG, "Sent GET to /getMe");
    esp_err_t err = esp_http_client_perform(client);
    if (err != ESP_OK) {
        return err;
    }
    int status_code = esp_http_client_get_status_code(client);
    if (status_code >= 400) {
        ESP_LOGE(TAG,
                 "HTTPS request failed with error %d. Is your telegram token set correctly?",
                 status_code);
        return ESP_FAIL;
    }

    ESP_LOGD(TAG,
             "HTTPS status = %d, content_length = %" PRId64,
             status_code,
             esp_http_client_get_content_length(client));
    err = json_parse_getme(local_response_buffer);
    if (err != ESP_OK) {
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "Logged in to bot %s.", bot.username);
    return ESP_OK;
}

static esp_err_t json_parse_getme(char *resp_buf)
{
    ESP_LOGD(TAG, "Received JSON string: %s", resp_buf);

    jparse_ctx_t jctx;
    int result = json_parse_start(&jctx, resp_buf, (int)strlen(resp_buf));
    if (result != OS_SUCCESS) {
        ESP_LOGE(TAG, "JSON parser failed to start!");
        return ESP_FAIL;
    }

    result = json_obj_get_object(&jctx, "result");
    if (result != OS_SUCCESS) {
        ESP_LOGE(TAG, "Entering result object failed!");
        json_parse_end(&jctx);
        return ESP_FAIL;
    }

    result = json_obj_get_string(&jctx, "username", bot.username, sizeof(bot.username));

    if (result != OS_SUCCESS) {
        ESP_LOGE(TAG, "Failed to extract username");
        json_parse_end(&jctx);
        return ESP_FAIL;
    }
    json_parse_end(&jctx);
    return ESP_OK;
}

// ------------------------------ /getUpdates ---------------------------------
esp_err_t telegram_getupdates(void)
{
    char url[256];
    int ret = snprintf(url,
                       sizeof(url),
                       "https://api.telegram.org/bot" APP_BOT_TOKEN
                       "/getUpdates?limit=1&timeout=%d&offset=%" PRId32,
                       TIMEOUT_SECS,
                       bot.update_id);
    if (ret < 0 || ret >= sizeof(url)) {
        ESP_LOGE(TAG, "URL construction failed or truncated.");
        return ESP_FAIL;
    }
    esp_http_client_set_url(client, url);

    ESP_LOGD(TAG,
             "Sent GET to /getUpdates?limit=1&timeout=%d&offset=%" PRId32,
             TIMEOUT_SECS,
             bot.update_id);
    esp_err_t err = esp_http_client_perform(client); // blocking call
    if (err != ESP_OK) {
        return err;
    }
    int status_code = esp_http_client_get_status_code(client);
    if (status_code >= 400) {
        ESP_LOGE(TAG, "HTTPS request failed with error %d.", status_code);
        return ESP_FAIL;
    }

    ESP_LOGD(TAG,
             "HTTPS status = %d, content_length = %" PRId64,
             status_code,
             esp_http_client_get_content_length(client));
    err = json_parse_getupdates(local_response_buffer, sizeof(local_response_buffer));
    if (err != ESP_OK) {
        return ESP_FAIL;
    }
    bot.update_id += 1;
    return ESP_OK;
}

static esp_err_t extract_result_id(char *src_buf, size_t src_len, char *dest_buf, size_t dest_len)
{
/*
 * In the JSON telegram sends back, update id starts at index 34.
 * {"ok":true,"result":[{"update_id":550552514,"message"...
 *                                  ^         ^
 * We need the value between index 34 and the next comma.
 */
#define START_INDEX 34
    if (src_len < START_INDEX) {
        ESP_LOGE(TAG, "Extracting update id failed!");
        return ESP_FAIL;
    }
    const char *start_ptr = src_buf + START_INDEX;
    const char *comma_ptr = strchr(start_ptr, ',');

    if (comma_ptr == NULL) {
        ESP_LOGE(TAG, "Failed to extract string!");
        return ESP_FAIL;
    }

    size_t len = (size_t)comma_ptr - (size_t)start_ptr;
    if (len + 1 > dest_len) {
        ESP_LOGE(TAG, "Destination buffer too small for update id!");
        return ESP_FAIL;
    }

    memcpy(dest_buf, start_ptr, len);
    dest_buf[len] = '\0';

    ESP_LOGD(TAG, "Extracted update id: %s", dest_buf);
    return ESP_OK;
}

static esp_err_t json_parse_getupdates(char *resp_buf, size_t resp_len)
{
    ESP_LOGD(TAG, "Received JSON string: %s", resp_buf);

    jparse_ctx_t jctx;
    int result = json_parse_start(&jctx, resp_buf, (int)strlen(resp_buf));
    if (result != OS_SUCCESS) {
        ESP_LOGI(TAG, "JSON parser failed to start! Malformed JSON?");
        ESP_LOGI(TAG, "Attempting to extract update id...");
        char result_id_buf[50]; // enough to hold update id
        esp_err_t err = extract_result_id(resp_buf, resp_len, result_id_buf, sizeof(result_id_buf));
        if (err == ESP_OK) {
            bot.update_id = (uint32_t)strtoul(result_id_buf, NULL, 10);
        } else {
            return ESP_FAIL;
        }
        return ESP_OK;
    }

    int num_elem = 0;
    result = json_obj_get_array(&jctx, "result", &num_elem);

    if (result != OS_SUCCESS) {
        ESP_LOGE(TAG, "Entering result object failed!");
        json_parse_end(&jctx);
        return ESP_FAIL;
    } else {
        if (num_elem == 0) {
            ESP_LOGD(TAG, "Nothing in result object.");
            json_parse_end(&jctx);
            return ESP_FAIL;
        }
    }

    result = json_arr_get_object(&jctx, 0);
    if (result != OS_SUCCESS) {
        ESP_LOGE(TAG, "Entering object failed!");
        json_parse_end(&jctx);
        return ESP_FAIL;
    }

    int64_t val = 0LL;
    result = json_obj_get_int64(&jctx, "update_id", &val);
    ESP_LOGD(TAG, "Read update id: %" PRId64, val);
    if (result != OS_SUCCESS) {
        ESP_LOGE(TAG, "Failed to extract update_id");
        json_parse_end(&jctx);
        return ESP_FAIL;
    }
    bot.update_id = (uint32_t)val;

    result = json_obj_get_object(&jctx, "message");
    if (result != OS_SUCCESS) {
        ESP_LOGE(TAG, "Entering message object failed!");
        return ESP_FAIL;
    }

    result = json_obj_get_string(&jctx, "text", update.message, (int)sizeof(update.message));
    if (result != OS_SUCCESS) {
        ESP_LOGE(TAG, "Extracting text failed.");
        return ESP_FAIL;
    }
    ESP_LOGE(TAG, "Saved message text: %s", update.message);

    json_parse_end(&jctx);
    return ESP_OK;
}
