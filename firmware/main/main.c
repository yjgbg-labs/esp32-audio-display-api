#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "nvs_flash.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "cJSON.h"
#include "lvgl.h"
#include "bsp/esp-bsp.h"
#include "esp_codec_dev.h"
#include "esp_codec_dev_defaults.h"
#include "esp_heap_caps.h"

static const char *TAG = "app";

/* ---- WiFi ---- */
#define WIFI_SSID       CONFIG_WIFI_SSID
#define WIFI_PASSWORD   CONFIG_WIFI_PASSWORD
#define WIFI_CONNECTED_BIT BIT0
#define WIFI_FAIL_BIT     BIT1

static EventGroupHandle_t wifi_event_group;
static int wifi_retry_count = 0;
#define WIFI_MAX_RETRY 5

/* ---- HTTP ---- */
static httpd_handle_t http_server = NULL;

/* ---- WebSocket client tracking ---- */
#define MAX_WS_CLIENTS 4
static int ws_audio_clients[MAX_WS_CLIENTS] = {-1,-1,-1,-1};
static int ws_touch_clients[MAX_WS_CLIENTS] = {-1,-1,-1,-1};

/* ---- Audio ---- */
static esp_codec_dev_handle_t mic_dev = NULL;
static esp_codec_dev_handle_t spk_dev = NULL;
#define AUDIO_SAMPLE_RATE  16000
#define AUDIO_BIT_BITS     16
#define AUDIO_CHUNK_MS     40  /* send every 40ms */

/* ---- Display ---- */
static lv_display_t *display = NULL;
static lv_obj_t *bg_rect = NULL;

LV_FONT_DECLARE(lv_font_montserrat_16);
LV_FONT_DECLARE(lv_font_montserrat_24);

/* ===================================================================
 * WiFi
 * =================================================================== */

static void wifi_event_handler(void *arg, esp_event_base_t base,
                               int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        if (wifi_retry_count < WIFI_MAX_RETRY) {
            esp_wifi_connect();
            wifi_retry_count++;
            ESP_LOGW(TAG, "WiFi retry %d/%d", wifi_retry_count, WIFI_MAX_RETRY);
        } else {
            xEventGroupSetBits(wifi_event_group, WIFI_FAIL_BIT);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;
        ESP_LOGI(TAG, "WiFi OK, IP: " IPSTR, IP2STR(&ev->ip_info.ip));
        wifi_retry_count = 0;
        xEventGroupSetBits(wifi_event_group, WIFI_CONNECTED_BIT);
    }
}

static void wifi_init_sta(void)
{
    wifi_event_group = xEventGroupCreate();
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    esp_event_handler_instance_t any_id, got_ip;
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, &any_id));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, &got_ip));

    wifi_config_t wcfg = {0};
    strncpy((char *)wcfg.sta.ssid, WIFI_SSID, sizeof(wcfg.sta.ssid));
    strncpy((char *)wcfg.sta.password, WIFI_PASSWORD, sizeof(wcfg.sta.password));
    wcfg.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wcfg));
    ESP_ERROR_CHECK(esp_wifi_start());
    /* Disable power save for low-latency response */
    esp_wifi_set_ps(WIFI_PS_NONE);
    ESP_LOGI(TAG, "WiFi connecting to %s...", WIFI_SSID);

    EventBits_t bits = xEventGroupWaitBits(wifi_event_group,
        WIFI_CONNECTED_BIT | WIFI_FAIL_BIT, pdFALSE, pdFALSE, portMAX_DELAY);

    if (bits & WIFI_CONNECTED_BIT) ESP_LOGI(TAG, "WiFi connected");
    else ESP_LOGE(TAG, "WiFi FAILED");
}

/* ===================================================================
 * WebSocket helpers
 * =================================================================== */

static void ws_send_all(int *clients, const char *data, int len)
{
    httpd_ws_frame_t pkt = {
        .final = true, .fragmented = false,
        .type = HTTPD_WS_TYPE_TEXT,
        .payload = (uint8_t *)data, .len = len,
    };
    for (int i = 0; i < MAX_WS_CLIENTS; i++) {
        if (clients[i] >= 0) {
            if (httpd_ws_send_frame_async(http_server, clients[i], &pkt) != ESP_OK)
                clients[i] = -1;
        }
    }
}

static void ws_send_audio(uint8_t *data, size_t len)
{
    httpd_ws_frame_t pkt = {
        .final = true, .fragmented = false,
        .type = HTTPD_WS_TYPE_BINARY,
        .payload = data, .len = len,
    };
    for (int i = 0; i < MAX_WS_CLIENTS; i++) {
        if (ws_audio_clients[i] >= 0) {
            if (httpd_ws_send_frame_async(http_server, ws_audio_clients[i], &pkt) != ESP_OK)
                ws_audio_clients[i] = -1;
        }
    }
}

static void ws_add(int *clients, int fd)
{
    for (int i = 0; i < MAX_WS_CLIENTS; i++) {
        if (clients[i] < 0) { clients[i] = fd; return; }
    }
    ESP_LOGW(TAG, "max WS clients reached");
}

static void ws_remove(int *clients, int fd)
{
    for (int i = 0; i < MAX_WS_CLIENTS; i++) {
        if (clients[i] == fd) { clients[i] = -1; return; }
    }
}

/* ===================================================================
 * API: POST /api/display/text
 * Body: {"msg":"hello","x":0,"y":0,"color":"#FF0000","size":2}
 * =================================================================== */

static esp_err_t api_display_text(httpd_req_t *req)
{
    char buf[512];
    int len = req->content_len < (int)sizeof(buf)-1 ? req->content_len : (int)sizeof(buf)-1;
    httpd_req_recv(req, buf, len);
    buf[len] = '\0';

    cJSON *j = cJSON_Parse(buf);
    if (!j) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad json"); return ESP_FAIL; }

    const char *msg = cJSON_GetObjectItem(j, "msg")->valuestring;
    if (!msg) { cJSON_Delete(j); httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "need msg"); return ESP_FAIL; }

    int x = 0, y = 0, size = 2;
    if (cJSON_GetObjectItem(j, "x")) x = cJSON_GetObjectItem(j, "x")->valueint;
    if (cJSON_GetObjectItem(j, "y")) y = cJSON_GetObjectItem(j, "y")->valueint;
    if (cJSON_GetObjectItem(j, "size")) size = cJSON_GetObjectItem(j, "size")->valueint;

    int r = 255, g = 255, b = 255;
    if (cJSON_GetObjectItem(j, "color"))
        sscanf(cJSON_GetObjectItem(j, "color")->valuestring, "#%02x%02x%02x", &r, &g, &b);

    bsp_display_lock(2000);
    lv_obj_t *lb = lv_label_create(lv_layer_top());
    lv_label_set_text(lb, msg);
    lv_obj_set_style_text_color(lb, lv_color_make(r,g,b), 0);
    lv_obj_set_style_text_font(lb,
        size>=2 ? &lv_font_montserrat_24 : &lv_font_montserrat_16, 0);
    lv_obj_set_pos(lb, x, y);
    bsp_display_unlock();

    ESP_LOGI(TAG, "text: %s (%d,%d)", msg, x, y);
    cJSON_Delete(j);
    httpd_resp_sendstr(req, "{\"ok\":true}");
    return ESP_OK;
}

/* ===================================================================
 * API: POST /api/display/clear
 * =================================================================== */

static esp_err_t api_display_clear(httpd_req_t *req)
{
    bsp_display_lock(2000);
    lv_obj_clean(lv_layer_top());
    if (bg_rect) { lv_obj_delete(bg_rect); bg_rect = NULL; }
    bsp_display_unlock();
    ESP_LOGI(TAG, "display cleared");
    httpd_resp_sendstr(req, "{\"ok\":true}");
    return ESP_OK;
}

/* ===================================================================
 * API: POST /api/display/color
 * Body: {"color":"#0000FF"}
 * =================================================================== */

static esp_err_t api_display_color(httpd_req_t *req)
{
    char buf[64];
    int len = req->content_len < (int)sizeof(buf)-1 ? req->content_len : (int)sizeof(buf)-1;
    httpd_req_recv(req, buf, len);
    buf[len] = '\0';

    cJSON *j = cJSON_Parse(buf);
    if (!j) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad json"); return ESP_FAIL; }

    int r=0, g=0, b=0;
    const char *color = "000000";
    if (cJSON_GetObjectItem(j, "color"))
        color = cJSON_GetObjectItem(j, "color")->valuestring + 1;
    sscanf(color, "%02x%02x%02x", &r, &g, &b);

    bsp_display_lock(2000);
    lv_obj_t *scr = lv_screen_active();
    int sw = lv_obj_get_width(scr);
    int sh = lv_obj_get_height(scr);
    int dw = lv_display_get_horizontal_resolution(display);
    int dh = lv_display_get_vertical_resolution(display);
    /* Read coords too — maybe screen origin is offset */
    int sx = lv_obj_get_x(scr);
    int sy = lv_obj_get_y(scr);
    ESP_LOGI(TAG, "screen=(%d,%d) %dx%d display=%dx%d", sx, sy, sw, sh, dw, dh);
    /* Force screen to full display size, kill all padding/border/radius */
    lv_obj_set_size(scr, dw, dh);
    lv_obj_set_pos(scr, 0, 0);
    lv_obj_set_style_pad_left(scr, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_right(scr, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_top(scr, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_bottom(scr, 0, LV_PART_MAIN);
    lv_obj_set_style_border_width(scr, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(scr, 0, LV_PART_MAIN);
    lv_obj_set_style_bg_color(scr, lv_color_make(r,g,b), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_invalidate(scr);
    bsp_display_unlock();

    cJSON_Delete(j);
    httpd_resp_sendstr(req, "{\"ok\":true}");
    return ESP_OK;
}

/* ===================================================================
 * API: POST /api/display/brightness
 * Body: {"val":128}
 * =================================================================== */

static esp_err_t api_display_brightness(httpd_req_t *req)
{
    char buf[64];
    int len = req->content_len < (int)sizeof(buf)-1 ? req->content_len : (int)sizeof(buf)-1;
    httpd_req_recv(req, buf, len);
    buf[len] = '\0';

    cJSON *j = cJSON_Parse(buf);
    int val = 128;
    if (j && cJSON_GetObjectItem(j, "val"))
        val = cJSON_GetObjectItem(j, "val")->valueint;
    cJSON_Delete(j);

    int pct = val * 100 / 255;
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;

    bsp_display_lock(2000);
    bsp_display_brightness_set(pct);
    bsp_display_unlock();

    ESP_LOGI(TAG, "brightness: %d%%", pct);
    httpd_resp_sendstr(req, "{\"ok\":true}");
    return ESP_OK;
}

/* ===================================================================
 * API: POST /api/speaker/play
 * Body: raw PCM 16-bit mono binary
 * =================================================================== */

static esp_err_t api_speaker_play(httpd_req_t *req)
{
    int total = req->content_len;
    if (total <= 0 || total > 256*1024) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad size");
        return ESP_FAIL;
    }
    uint8_t *buf = malloc(total);
    if (!buf) { httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "oom"); return ESP_FAIL; }

    int got = 0;
    while (got < total) {
        int n = httpd_req_recv(req, (char *)(buf+got), total-got);
        if (n <= 0) break;
        got += n;
    }
    if (spk_dev) esp_codec_dev_write(spk_dev, buf, got);
    free(buf);
    ESP_LOGI(TAG, "speaker: %d bytes played", got);
    httpd_resp_sendstr(req, "{\"ok\":true}");
    return ESP_OK;
}

/* ===================================================================
 * API: GET /api/status
 * =================================================================== */

static esp_err_t api_status(httpd_req_t *req)
{
    char json[512];
    size_t free_int = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    size_t free_dma = heap_caps_get_free_size(MALLOC_CAP_DMA);
    size_t free_psram = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    size_t largest_dma = heap_caps_get_largest_free_block(MALLOC_CAP_DMA);
    size_t largest_int = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    snprintf(json, sizeof(json),
        "{\"chip\":\"ESP32-S3\",\"free_int\":%u,\"largest_int\":%u,"
        "\"free_dma\":%u,\"largest_dma\":%u,\"free_psram\":%u}",
        (unsigned)free_int, (unsigned)largest_int,
        (unsigned)free_dma, (unsigned)largest_dma,
        (unsigned)free_psram);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, json);
    return ESP_OK;
}

/* ===================================================================
 * WebSocket
 * =================================================================== */

static esp_err_t ws_handler(httpd_req_t *req)
{
    int fd = httpd_req_to_sockfd(req);

    if (req->method == HTTP_GET) {
        /* Handshake: register client */
        if (strstr(req->uri, "/ws/audio")) {
            ws_add(ws_audio_clients, fd);
            ESP_LOGI(TAG, "audio WS client fd=%d", fd);
        } else if (strstr(req->uri, "/ws/touch")) {
            ws_add(ws_touch_clients, fd);
            ESP_LOGI(TAG, "touch WS client fd=%d", fd);
        }
        return ESP_OK;
    }

    /* Data frame */
    httpd_ws_frame_t pkt;
    memset(&pkt, 0, sizeof(pkt));
    esp_err_t ret = httpd_ws_recv_frame(req, &pkt, 0);
    if (ret != ESP_OK) return ret;

    if (pkt.type == HTTPD_WS_TYPE_CLOSE) {
        if (strstr(req->uri, "/ws/audio")) ws_remove(ws_audio_clients, fd);
        else if (strstr(req->uri, "/ws/touch")) ws_remove(ws_touch_clients, fd);
        return ESP_OK;
    }

    if (pkt.type == HTTPD_WS_TYPE_TEXT && pkt.len > 0) {
        uint8_t *pl = malloc(pkt.len + 1);
        if (!pl) return ESP_ERR_NO_MEM;
        httpd_ws_recv_frame(req, &pkt, pkt.len);
        pl[pkt.len] = '\0';

        cJSON *j = cJSON_Parse((char *)pl);
        if (j) {
            cJSON *cmd = cJSON_GetObjectItem(j, "cmd");
            if (cmd && strcmp(cmd->valuestring, "text") == 0) {
                const char *m = cJSON_GetObjectItem(j, "msg")->valuestring;
                if (m) {
                    bsp_display_lock(2000);
                    lv_obj_t *lb = lv_label_create(lv_layer_top());
                    lv_label_set_text(lb, m);
                    lv_obj_set_style_text_font(lb, &lv_font_montserrat_24, 0);
                    bsp_display_unlock();
                }
            } else if (cmd && strcmp(cmd->valuestring, "clear") == 0) {
                bsp_display_lock(2000);
                lv_obj_clean(lv_layer_top());
                bsp_display_unlock();
            }
            cJSON_Delete(j);
        }
        free(pl);
    }
    return ESP_OK;
}

/* ===================================================================
 * HTTP server
 * =================================================================== */

static void start_http_server(void)
{
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.max_uri_handlers = 16;
    cfg.max_open_sockets = 7;
    cfg.lru_purge_enable = true;
    cfg.stack_size = 8192;

    ESP_ERROR_CHECK(httpd_start(&http_server, &cfg));

    httpd_register_uri_handler(http_server, &(httpd_uri_t){
        .uri="/api/status", .method=HTTP_GET, .handler=api_status});
    httpd_register_uri_handler(http_server, &(httpd_uri_t){
        .uri="/api/display/text", .method=HTTP_POST, .handler=api_display_text});
    httpd_register_uri_handler(http_server, &(httpd_uri_t){
        .uri="/api/display/clear", .method=HTTP_POST, .handler=api_display_clear});
    httpd_register_uri_handler(http_server, &(httpd_uri_t){
        .uri="/api/display/color", .method=HTTP_POST, .handler=api_display_color});
    httpd_register_uri_handler(http_server, &(httpd_uri_t){
        .uri="/api/display/brightness", .method=HTTP_POST, .handler=api_display_brightness});
    httpd_register_uri_handler(http_server, &(httpd_uri_t){
        .uri="/api/speaker/play", .method=HTTP_POST, .handler=api_speaker_play});
    httpd_register_uri_handler(http_server, &(httpd_uri_t){
        .uri="/ws/audio", .method=HTTP_GET, .handler=ws_handler,
        .is_websocket=true, .handle_ws_control_frames=true});
    httpd_register_uri_handler(http_server, &(httpd_uri_t){
        .uri="/ws/touch", .method=HTTP_GET, .handler=ws_handler,
        .is_websocket=true, .handle_ws_control_frames=true});
    httpd_register_uri_handler(http_server, &(httpd_uri_t){
        .uri="/ws/display", .method=HTTP_GET, .handler=ws_handler,
        .is_websocket=true, .handle_ws_control_frames=true});

    ESP_LOGI(TAG, "HTTP server on :80");
}

/* ===================================================================
 * Audio capture task
 * =================================================================== */

static void audio_task(void *arg)
{
    int chunk = (AUDIO_SAMPLE_RATE * (AUDIO_BIT_BITS/8) * AUDIO_CHUNK_MS) / 1000;
    uint8_t *buf = malloc(chunk);
    if (!buf) { ESP_LOGE(TAG, "audio OOM"); vTaskDelete(NULL); return; }
    ESP_LOGI(TAG, "audio_task started, chunk=%d", chunk);

    while (1) {
        if (mic_dev) {
            int ret = esp_codec_dev_read(mic_dev, buf, chunk);
            /* esp_codec_dev_read: 0 = ESP_CODEC_DEV_OK (success), buf is filled */
            if (ret == 0) ws_send_audio(buf, chunk);
        }
        vTaskDelay(pdMS_TO_TICKS(AUDIO_CHUNK_MS));
    }
}

/* ===================================================================
 * Touch event task
 * =================================================================== */

static void touch_task(void *arg)
{
    lv_indev_t *indev = bsp_display_get_input_dev();
    int lx=-1, ly=-1, lp=0;

    while (1) {
        if (indev) {
            lv_point_t pt;
            lv_indev_get_point(indev, &pt);
            int p = (lv_indev_get_state(indev) == LV_INDEV_STATE_PRESSED);
            if (pt.x != lx || pt.y != ly || p != lp) {
                char b[128];
                snprintf(b, sizeof(b), "{\"x\":%d,\"y\":%d,\"press\":%d}", pt.x, pt.y, p);
                ws_send_all(ws_touch_clients, b, strlen(b));
                lx = pt.x; ly = pt.y; lp = p;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

/* ===================================================================
 * Main
 * =================================================================== */

void app_main(void)
{
    ESP_LOGI(TAG, "=== ESP32-S3 Audio-Display v1.0 ===");

    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }

    wifi_init_sta();

    ESP_LOGI(TAG, "Starting BSP...");
    display = bsp_display_start();
    assert(display);

    /* Show boot screen */
    bsp_display_lock(-1);
    lv_obj_t *lb = lv_label_create(lv_layer_top());
    lv_label_set_text(lb, "Audio-Display API\nReady");
    lv_obj_set_style_text_font(lb, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(lb, lv_color_white(), 0);
    lv_obj_align(lb, LV_ALIGN_CENTER, 0, 0);
    bsp_display_unlock();

    /* Audio */
    bsp_audio_init(NULL);
    mic_dev = bsp_audio_codec_microphone_init();
    spk_dev = bsp_audio_codec_speaker_init();

    if (mic_dev) {
        esp_codec_dev_sample_info_t info = {
            .sample_rate = AUDIO_SAMPLE_RATE,
            .channel = 1,
            .bits_per_sample = AUDIO_BIT_BITS,
        };
        esp_codec_dev_open(mic_dev, &info);
        ESP_LOGI(TAG, "Mic OK");
    }
    if (spk_dev) {
        esp_codec_dev_sample_info_t info = {
            .sample_rate = AUDIO_SAMPLE_RATE,
            .channel = 1,
            .bits_per_sample = AUDIO_BIT_BITS,
        };
        esp_codec_dev_open(spk_dev, &info);
        ESP_LOGI(TAG, "Speaker OK");
    }

    start_http_server();
    xTaskCreate(audio_task, "audio", 4096, NULL, 5, NULL);
    xTaskCreate(touch_task, "touch", 4096, NULL, 3, NULL);

    ESP_LOGI(TAG, "=== Ready ===");
    while (1) vTaskDelay(pdMS_TO_TICKS(10000));
}
