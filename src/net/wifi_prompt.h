/*
 * net/wifi_prompt — chọn Wi-Fi tương tác qua cổng serial (UART console).
 *
 * Luồng:
 *   1. Quét và in danh sách mạng bắt được (SSID, tín hiệu, kênh, bảo mật).
 *   2. Người dùng nhập số thứ tự ('r' quét lại, 'q' thoát).
 *   3. Mạng cần mật khẩu -> nhập mật khẩu (hiển thị dạng *).
 *   4. Kết nối. Thất bại -> báo lý do + gợi ý, cho nhập lại mật khẩu
 *      hoặc quay lại danh sách.
 *
 * Log tag "net.wifi.ui" cho mọi bước (chọn mạng, nhập sai, kết nối OK/lỗi).
 * Mật khẩu không bao giờ được log và được xoá khỏi RAM ngay sau khi dùng.
 *
 * Yêu cầu: net_wifi_init() đã thành công. Nhận phím từ cả cổng "UART"
 * (/dev/ttyUSB*) lẫn cổng "USB" (USB-Serial-JTAG, /dev/ttyACM*) của DevKitC-1.
 */

#ifndef PRINT_PULSE_WIFI_PROMPT_H
#define PRINT_PULSE_WIFI_PROMPT_H

#include <stdint.h>

#include "esp_err.h"

/*
 * Chặn tới khi người dùng kết nối thành công hoặc chọn thoát.
 *   timeout_ms: thời gian chờ tối đa cho MỖI lần kết nối (0 = theo số lần thử).
 * Trả về:
 *   ESP_OK                 đã có IP
 *   ESP_ERR_NOT_FINISHED   người dùng nhập 'q' để thoát
 *   ESP_ERR_NOT_SUPPORTED  không có cổng console nào nhận được phím
 *   ESP_ERR_INVALID_STATE  chưa net_wifi_init()
 *   mã esp_err_t khác      lỗi UART / bộ nhớ (đã log)
 */
esp_err_t net_wifi_prompt_connect(uint32_t timeout_ms);

#endif /* PRINT_PULSE_WIFI_PROMPT_H */
