#include "esp_log.h"
#include "nvs_flash.h"

#include "net/wifi.h"
#include "net/wifi_prompt.h"

static const char *TAG = "main";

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
        ESP_LOGE(TAG, "Chưa có mạng (%s), state=%s", esp_err_to_name(err),
                 net_wifi_state_str(net_wifi_get_state()));
        return;
    }
    ESP_LOGI(TAG, "Wi-Fi sẵn sàng");
}
