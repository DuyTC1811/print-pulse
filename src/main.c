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
#include "util/json.h"

// Chu kỳ gửi dữ liệu lên server.
#ifndef PUSH_PERIOD_MS
#define PUSH_PERIOD_MS 5000
#endif

static const char* TAG = "[APP-MAIN]: >>> ";

void app_main(void) {
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS cần xoá (%s), đang xoá và init lại", esp_err_to_name(err));
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    if (net_wifi_init() != ESP_OK) {
        ESP_LOGE(TAG, "Init Wi-Fi thất bại, xem log net.wifi ở trên");
        return;
    }

    // Quét Wi-Fi, cho chọn mạng + nhập mật khẩu qua serial, rồi kết nối.
    // Timeout 30 s cho mỗi lần thử kết nối.
    err = net_wifi_prompt_connect(30000);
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
            err = util_json_build(body, sizeof(body), fields, sizeof(fields) / sizeof(fields[0]), &len);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "Push #%" PRIu32 ": build JSON thất bại: %s", seq - 1, esp_err_to_name(err));
            } else {
                int status = 0;
                err = push_ingest_send(body, len, &status);
                if (err != ESP_OK) {
                    ESP_LOGE(TAG, "Push #%" PRIu32 " thất bại: %s (HTTP %d)", seq - 1, esp_err_to_name(err), status);
                }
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
