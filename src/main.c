#include <inttypes.h>
#include <stdio.h>

#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"

#include "net/wifi.h"
#include "net/wifi_prompt.h"
#include "push/ingest.h"
#include "secrets.h"
#include "ui/status_led.h"
#include "util/json.h"

// Chu kỳ gửi dữ liệu lên server.
#ifndef PUSH_PERIOD_MS
#define PUSH_PERIOD_MS 5000
#endif

static const char* TAG = "[APP-MAIN]: >>> ";

// Wi-Fi hardcode trong include/secrets.h (PP_WIFI_SSID / PP_WIFI_PASSWORD).
// Timeout cho mỗi lần thử kết nối.
#define WIFI_CONNECT_TIMEOUT_MS 30000
// Không vào được mạng: nghỉ bao lâu trước lần thử tiếp.
#define WIFI_RETRY_WAIT_MS 10000

// Kết nối Wi-Fi trong secrets.h, thử lại tới khi vào được (sau khi mất điện,
// router thường khởi động chậm hơn board). SSID để trống: chọn mạng qua serial.
static esp_err_t wifi_bring_up(void) {
    if (PP_WIFI_SSID[0] == '\0') {
        ESP_LOGW(TAG, "PP_WIFI_SSID trong include/secrets.h đang trống: chọn mạng qua serial");
        return net_wifi_prompt_connect(WIFI_CONNECT_TIMEOUT_MS);
    }

    for (uint32_t attempt = 1;; attempt++) {
        ESP_LOGI(TAG, "Kết nối Wi-Fi \"%s\" từ secrets.h (lần %" PRIu32 ")", PP_WIFI_SSID, attempt);
        const esp_err_t err = net_wifi_connect(nullptr, nullptr, WIFI_CONNECT_TIMEOUT_MS);
        if (err == ESP_OK) {
            ESP_LOGI(TAG, "Đã kết nối \"%s\" sau %" PRIu32 " lần", PP_WIFI_SSID, attempt);
            return ESP_OK;
        }
        if (err == ESP_ERR_INVALID_ARG || err == ESP_ERR_INVALID_STATE) {
            // Sai độ dài SSID/mật khẩu hoặc chưa init: thử lại cũng không khác.
            ESP_LOGE(TAG, "Không thể kết nối (%s): kiểm tra include/secrets.h", esp_err_to_name(err));
            return err;
        }

        // Dừng việc thử lại trong nền của net_wifi trước khi tự thử lần mới.
        if (net_wifi_get_state() == NET_WIFI_STATE_CONNECTING) {
            const esp_err_t de = net_wifi_disconnect();
            if (de != ESP_OK) {
                ESP_LOGE(TAG, "Không dừng được kết nối nền: %s", esp_err_to_name(de));
            }
        }
        const uint8_t reason = net_wifi_last_disconnect_reason();
        ESP_LOGW(TAG, "Chưa vào được \"%s\" (%s, lý do=%s — %s), thử lại sau %d s", PP_WIFI_SSID, esp_err_to_name(err),
                 net_wifi_reason_str(reason), net_wifi_reason_hint(reason), WIFI_RETRY_WAIT_MS / 1000);
        vTaskDelay(pdMS_TO_TICKS(WIFI_RETRY_WAIT_MS));
    }
}

void app_main(void) {
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS cần xoá (%s), đang xoá và init lại", esp_err_to_name(err));
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    // LED chỉ để báo trạng thái: lỗi thì vẫn chạy tiếp, chỉ là không nháy.
    err = status_led_init();
    const bool led_ready = (err == ESP_OK);
    if (!led_ready) {
        ESP_LOGW(TAG, "Init LED trạng thái thất bại (%s), chạy tiếp không có LED", esp_err_to_name(err));
    }

    if (net_wifi_init() != ESP_OK) {
        ESP_LOGE(TAG, "Init Wi-Fi thất bại, xem log net.wifi ở trên");
        return;
    }

    // Tự kết nối Wi-Fi đã lưu; chưa có thì cho chọn mạng + nhập mật khẩu qua serial.
    err = wifi_bring_up();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Chưa có mạng (%s), state=%s", esp_err_to_name(err), net_wifi_state_str(net_wifi_get_state()));
        return;
    }
    ESP_LOGI(TAG, "Wi-Fi sẵn sàng");

    // TẠM: gửi định kỳ gói text "key=value" lên endpoint test (PUSH_INGEST_URL).
    err = push_ingest_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Init push thất bại: %s", esp_err_to_name(err));
        return;
    }

    constexpr TickType_t period = pdMS_TO_TICKS(PUSH_PERIOD_MS);
    TickType_t last_wake = xTaskGetTickCount();
    uint32_t seq = 0;
    for (;;) {
        bool sent_ok = false;
        char input[128];
        const int n = snprintf(input, sizeof(input),
                               "dev=print-pulse seq=%" PRIu32 " uptime_ms=%" PRId64 " heap_free=%" PRIu32, seq++,
                               esp_timer_get_time() / 1000, (uint32_t) esp_get_free_heap_size());
        if (n < 0 || (size_t) n >= sizeof(input)) {
            ESP_LOGE(TAG, "Push #%" PRIu32 ": format input thất bại (n=%d, cap=%u)", seq - 1, n,
                     (unsigned) sizeof(input));
        } else {
            const util_json_field_t fields[] = {
                    UTIL_JSON_STR("input", input),
            };
            char body[256];
            size_t len = 0;
            err = json_build(body, sizeof(body), fields, sizeof(fields) / sizeof(fields[0]), &len);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "Push #%" PRIu32 ": build JSON thất bại: %s", seq - 1, esp_err_to_name(err));
            } else {
                int status = 0;
                err = push_ingest_send(body, len, &status);
                if (err != ESP_OK) {
                    ESP_LOGE(TAG, "Push #%" PRIu32 " thất bại: %s (HTTP %d)", seq - 1, esp_err_to_name(err), status);
                } else {
                    sent_ok = true;
                }
            }
        }

        // Nháy xanh khi gửi thành công, đỏ khi thất bại (gồm cả lỗi build dữ liệu).
        // LED init lỗi thì bỏ qua (đã cảnh báo lúc khởi động).
        if (led_ready) {
            const esp_err_t le = sent_ok ? status_led_signal_ok() : status_led_signal_fail();
            if (le != ESP_OK) {
                ESP_LOGW(TAG, "Push #%" PRIu32 ": không nháy được LED: %s", seq - 1, esp_err_to_name(le));
            }
        }

        // Giữ nhịp đều PUSH_PERIOD_MS. Nếu lần gửi chậm hơn cả chu kỳ thì
        // tính lại mốc thay vì gửi dồn liên tiếp để bù.
        if (xTaskDelayUntil(&last_wake, period) == pdFALSE) {
            ESP_LOGW(TAG, "Push #%" PRIu32 " chậm hơn chu kỳ %d ms", seq - 1, PUSH_PERIOD_MS);
            last_wake = xTaskGetTickCount();
        }
    }
}
