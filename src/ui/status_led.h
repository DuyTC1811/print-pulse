/*
 * Created by duytran on 12/11/26.
 *
 * ui/status_led — nháy LED RGB (WS2812) trên board để báo kết quả. Viết bằng C.
 *
 * ESP32-S3-DevKitC-1 có sẵn một LED RGB địa chỉ hoá (WS2812, thứ tự GRB):
 *   - board v1.0: GPIO48 (mặc định ở đây)
 *   - board v1.1: GPIO38 -> build với -DSTATUS_LED_GPIO=38
 * LED được điều khiển bằng RMT (driver esp_driver_rmt), không cần thư viện
 * ngoài.
 *
 * Log (tag "ui.led"): init/deinit OK hoặc lỗi kèm esp_err_to_name; lỗi khi
 * gửi màu ra LED. Nháy thành công chỉ log mức D để không làm rối log.
 *
 * Bộ nhớ: kênh RMT + encoder tạo ở status_led_init(), giải phóng ở
 * status_led_deinit() hoặc tự giải phóng nếu init lỗi giữa chừng.
 *
 * Luồng: KHÔNG thread-safe. Gọi từ cùng một task. Các hàm nháy CHẶN (blocking)
 * trong suốt thời gian nháy.
 */

#ifndef PRINT_PULSE_STATUS_LED_H
#define PRINT_PULSE_STATUS_LED_H

#include <stdint.h>

#include "esp_err.h"

/* ---- Cấu hình (override bằng -D trong build flags) ----------------------*/

#ifndef STATUS_LED_GPIO
#define STATUS_LED_GPIO 48
#endif

/* Mức nghỉ của đường data. 1 = CAO: giữ sáng đèn đỏ (cạnh chân 18) trên board
 * này, vốn nối vào GPIO48 và sáng khi GPIO48 cao. 0 = THẤP như WS2812 chuẩn. */
#ifndef STATUS_LED_IDLE_HIGH
#define STATUS_LED_IDLE_HIGH 1
#endif

/* Độ sáng tối đa của mỗi kênh màu (0..255). WS2812 ở 255 rất chói. */
#ifndef STATUS_LED_BRIGHTNESS
#define STATUS_LED_BRIGHTNESS 40
#endif

_Static_assert(STATUS_LED_BRIGHTNESS > 0 && STATUS_LED_BRIGHTNESS <= 255, "STATUS_LED_BRIGHTNESS phải trong 1..255");

/* ---- Vòng đời -----------------------------------------------------------*/

/* Tạo kênh RMT, tắt LED. Gọi lại khi đã init: log cảnh báo, trả ESP_OK. */
esp_err_t status_led_init(void);

/* Tắt LED, giải phóng kênh RMT + encoder. Chưa init: không làm gì. */
void status_led_deinit(void);

/* ---- Điều khiển ---------------------------------------------------------*/

/* Đặt màu (0..255 mỗi kênh, được scale theo STATUS_LED_BRIGHTNESS). */
esp_err_t status_led_set(uint8_t r, uint8_t g, uint8_t b);

/* Tắt LED. */
esp_err_t status_led_off(void);

/* Nháy màu (r,g,b) `times` lần: sáng on_ms, tắt off_ms. Chặn tới khi xong. */
esp_err_t status_led_blink(uint8_t r, uint8_t g, uint8_t b, uint32_t times, uint32_t on_ms, uint32_t off_ms);

/* Báo gửi thành công: nháy xanh lá 1 lần (~150 ms). */
esp_err_t status_led_signal_ok(void);

/* Báo gửi thất bại: nháy đỏ 3 lần (~900 ms). */
esp_err_t status_led_signal_fail(void);

#endif /* PRINT_PULSE_STATUS_LED_H */
