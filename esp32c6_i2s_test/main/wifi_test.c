/*
 * Wi-Fi coexistence test: does the RF bitstream on DATA_GPIO wreck the C6's
 * own Wi-Fi, the way it did on the ESP8266 (cnlohr/channel3 issues #9, #27)?
 *
 * SoftAP "c6rate" / "channel3test" at 192.168.4.1.
 *   GET /                status page with the current step
 *   GET /blob?kb=N       streams N KiB of junk, for throughput (default 1024)
 *   GET /next            advance to the next step
 *   GET /step?n=K        jump to step K (1-based)
 * Station joins, leaves (with reason code) and RSSI are logged on the console.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_wifi.h"
#include "esp_mac.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_log.h"
#include "esp_http_server.h"
#include "nvs_flash.h"
#include "wifi_test.h"

#define AP_SSID     "c6rate"
#define AP_PASS     "channel3test"
#define AP_CHANNEL  6

static const char *TAG = "wifi";
static QueueHandle_t s_step_q;

static void wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (id == WIFI_EVENT_AP_STACONNECTED) {
        wifi_event_ap_staconnected_t *e = data;
        ESP_LOGI(TAG, "station " MACSTR " joined (step %u)", MAC2STR(e->mac), (unsigned)step_current() + 1);
    } else if (id == WIFI_EVENT_AP_STADISCONNECTED) {
        wifi_event_ap_stadisconnected_t *e = data;
        ESP_LOGW(TAG, "station " MACSTR " left, reason %d (step %u)", MAC2STR(e->mac), e->reason,
                 (unsigned)step_current() + 1);
    }
}

static esp_err_t root_get(httpd_req_t *req)
{
    size_t cur = step_current();
    char buf[1024];
    int n = snprintf(buf, sizeof(buf),
        "<!DOCTYPE html><html><head><meta name=viewport content='width=device-width'>"
        "<title>c6rate</title></head><body style='font-family:sans-serif'>"
        "<h2>Step %u of %u</h2><p>%s</p>"
        "<p><a href='/next'>Next step</a> &middot; <a href='/blob?kb=1024'>Download 1 MiB</a></p>"
        "<p>Jump to:",
        (unsigned)cur + 1, (unsigned)step_count(), step_describe(cur));
    for (size_t i = 0; i < step_count() && n < (int)sizeof(buf) - 64; i++) {
        n += snprintf(buf + n, sizeof(buf) - n, " <a href='/step?n=%u'>%u</a>", (unsigned)i + 1, (unsigned)i + 1);
    }
    snprintf(buf + n, sizeof(buf) - n, "</p></body></html>");
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_sendstr(req, buf);
}

static esp_err_t blob_get(httpd_req_t *req)
{
    long kb = 1024;
    char q[32], v[12];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK &&
        httpd_query_key_value(q, "kb", v, sizeof(v)) == ESP_OK) {
        kb = strtol(v, NULL, 10);
    }
    if (kb < 1) kb = 1;
    if (kb > 65536) kb = 65536;

    static char chunk[1024];
    memset(chunk, 'x', sizeof(chunk));
    httpd_resp_set_type(req, "application/octet-stream");
    for (long i = 0; i < kb; i++) {
        if (httpd_resp_send_chunk(req, chunk, sizeof(chunk)) != ESP_OK) {
            ESP_LOGW(TAG, "blob aborted after %ld KiB (step %u)", i, (unsigned)step_current() + 1);
            return ESP_FAIL;
        }
    }
    return httpd_resp_send_chunk(req, NULL, 0);
}

static esp_err_t redirect_home(httpd_req_t *req)
{
    httpd_resp_set_status(req, "303 See Other");
    httpd_resp_set_hdr(req, "Location", "/");
    return httpd_resp_send(req, NULL, 0);
}

static esp_err_t next_get(httpd_req_t *req)
{
    size_t n = (step_current() + 1) % step_count();
    xQueueSend(s_step_q, &n, 0);
    vTaskDelay(pdMS_TO_TICKS(100));   /* let the step switch before the page reloads */
    return redirect_home(req);
}

static esp_err_t step_get(httpd_req_t *req)
{
    char q[16], v[8];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK &&
        httpd_query_key_value(q, "n", v, sizeof(v)) == ESP_OK) {
        long k = strtol(v, NULL, 10);
        if (k >= 1 && (size_t)k <= step_count()) {
            size_t n = (size_t)k - 1;
            xQueueSend(s_step_q, &n, 0);
            vTaskDelay(pdMS_TO_TICKS(100));
        }
    }
    return redirect_home(req);
}

static void rssi_task(void *arg)
{
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(5000));
        wifi_sta_list_t list;
        if (esp_wifi_ap_get_sta_list(&list) == ESP_OK) {
            for (int i = 0; i < list.num; i++) {
                ESP_LOGI(TAG, "station " MACSTR " rssi %d dBm (step %u)", MAC2STR(list.sta[i].mac),
                         list.sta[i].rssi, (unsigned)step_current() + 1);
            }
        }
    }
}

void wifi_test_start(QueueHandle_t step_q)
{
    s_step_q = step_q;

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_ap();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event, NULL));

    wifi_config_t ap = {
        .ap = {
            .ssid = AP_SSID,
            .ssid_len = sizeof(AP_SSID) - 1,
            .password = AP_PASS,
            .channel = AP_CHANNEL,
            .max_connection = 2,
            .authmode = WIFI_AUTH_WPA2_PSK,
        },
    };
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap));
    ESP_ERROR_CHECK(esp_wifi_start());
    esp_wifi_set_ps(WIFI_PS_NONE);

    httpd_config_t hc = HTTPD_DEFAULT_CONFIG();
    hc.lru_purge_enable = true;
    httpd_handle_t srv = NULL;
    ESP_ERROR_CHECK(httpd_start(&srv, &hc));
    const httpd_uri_t uris[] = {
        { .uri = "/",     .method = HTTP_GET, .handler = root_get },
        { .uri = "/blob", .method = HTTP_GET, .handler = blob_get },
        { .uri = "/next", .method = HTTP_GET, .handler = next_get },
        { .uri = "/step", .method = HTTP_GET, .handler = step_get },
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        httpd_register_uri_handler(srv, &uris[i]);
    }

    xTaskCreate(rssi_task, "rssi", 3072, NULL, 3, NULL);
    ESP_LOGI(TAG, "AP \"%s\" / \"%s\" on channel %d, http://192.168.4.1/", AP_SSID, AP_PASS, AP_CHANNEL);
}
