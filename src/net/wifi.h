/*
 * Created by duytran on 12/7/26.
 *
 * net/wifi — trình kết nối Wi-Fi (chế độ STA) cho print-pulse. Viết bằng C.
 *
 * Log (tag "net.wifi") cho mọi sự kiện để dễ trace về sau:
 *   - khởi tạo / giải phóng từng bước (OK / lỗi kèm esp_err_t, heap trống)
 *   - mỗi lần thử kết nối (lần thứ mấy, chờ bao lâu)
 *   - kết nối L2 thành công (SSID, BSSID, kênh, bảo mật)
 *   - nhận IP thành công (IP, mask, gateway, RSSI, mất bao lâu)
 *   - mất kết nối (mã lý do + tên + gợi ý nguyên nhân, RSSI lúc rớt)
 *   - hết số lần thử / timeout / mất IP / tự kết nối lại
 *
 * Bộ nhớ:
 *   - Không hàm nào trả về con trỏ cần free(). Chuỗi trả về là hằng tĩnh.
 *   - Tham số chuỗi được module COPY; người gọi vẫn sở hữu và có thể giải phóng
 *     ngay sau khi hàm trả về.
 *   - Tài nguyên tạo trong net_wifi_init() được giải phóng bởi
 * net_wifi_deinit(), hoặc tự giải phóng nếu init lỗi giữa chừng.
 */

#ifndef PRINT_PULSE_WIFI_H
#define PRINT_PULSE_WIFI_H

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

/* ---- Cấu hình (override bằng -D trong build flags) --------------------*/

/* Số lần thử lại tối đa cho lần kết nối đầu tiên trước khi báo thất bại. */
#ifndef NET_WIFI_MAX_RETRY
#define NET_WIFI_MAX_RETRY 10
#endif

/* Backoff giữa các lần thử lại: bắt đầu từ MIN, nhân đôi mỗi lần, tối đa MAX.
 */
#ifndef NET_WIFI_BACKOFF_MIN_MS
#define NET_WIFI_BACKOFF_MIN_MS 500
#endif
#ifndef NET_WIFI_BACKOFF_MAX_MS
#define NET_WIFI_BACKOFF_MAX_MS 30000
#endif

/* Kiểm tra cấu hình lúc biên dịch: sai thì báo lỗi build thay vì lỗi lúc chạy.
 */
_Static_assert(NET_WIFI_MAX_RETRY > 0, "NET_WIFI_MAX_RETRY phải > 0");
_Static_assert(NET_WIFI_BACKOFF_MIN_MS > 0, "NET_WIFI_BACKOFF_MIN_MS phải > 0");
_Static_assert(NET_WIFI_BACKOFF_MAX_MS >= NET_WIFI_BACKOFF_MIN_MS,
               "NET_WIFI_BACKOFF_MAX_MS phải >= NET_WIFI_BACKOFF_MIN_MS");
_Static_assert(NET_WIFI_BACKOFF_MAX_MS <= 0x7FFFFFFF / 2, "NET_WIFI_BACKOFF_MAX_MS quá lớn (tràn khi nhân đôi)");

/* ---- Kiểu dữ liệu ---------------------------------------------------------
 */

typedef enum {
    NET_WIFI_STATE_UNINIT = 0, /* chưa gọi net_wifi_init() hoặc đã deinit */
    NET_WIFI_STATE_IDLE,       /* đã init, chưa kết nối */
    NET_WIFI_STATE_CONNECTING, /* đang kết nối / đang thử lại */
    NET_WIFI_STATE_CONNECTED,  /* đã có IP */
    NET_WIFI_STATE_FAILED,     /* hết số lần thử của lần kết nối đầu */
    NET_WIFI_STATE_STOPPED,    /* người dùng chủ động ngắt */
} net_wifi_state_t;

/* ---- Vòng đời -------------------------------------------------------------
 */

/*
 * Khởi tạo esp_netif, event loop mặc định, driver Wi-Fi ở chế độ STA.
 * Yêu cầu nvs_flash_init() đã được gọi trước đó.
 * Gọi lại khi đã init: log cảnh báo, trả ESP_OK.
 * Lỗi giữa chừng: giải phóng mọi thứ đã tạo, trạng thái về UNINIT, trả mã lỗi.
 */
esp_err_t net_wifi_init(void);

/*
 * Dừng Wi-Fi và giải phóng toàn bộ tài nguyên của module (event group, timer,
 * netif, driver, event handler). Sau đó có thể gọi lại net_wifi_init().
 * Không gọi đồng thời với net_wifi_connect() từ task khác.
 */
esp_err_t net_wifi_deinit(void);

/* ---- Kết nối --------------------------------------------------------------
 */

/*
 * Kết nối tới ssid/password và chặn tới khi có IP.
 *   ssid      : NULL -> dùng PP_WIFI_SSID trong secrets.h. Độ dài 1..32.
 *   password  : NULL -> dùng PP_WIFI_PASSWORD. Rỗng (mạng mở) hoặc 8..64 ký tự.
 *   timeout_ms: 0 -> chờ tới khi thành công hoặc hết NET_WIFI_MAX_RETRY lần
 * thử. Trả về: ESP_OK                 có IP ESP_ERR_INVALID_ARG ssid/password
 * sai độ dài ESP_ERR_INVALID_STATE  chưa net_wifi_init() ESP_ERR_TIMEOUT quá
 * timeout_ms (vẫn tiếp tục thử trong nền) ESP_FAIL               hết số lần thử
 *   mã esp_err_t khác      lỗi từ ESP-IDF (đã được log)
 * Sau khi đã có IP, nếu bị rớt module sẽ tự kết nối lại (không giới hạn số
 * lần).
 */
esp_err_t net_wifi_connect(const char* ssid, const char* password, uint32_t timeout_ms);

/* Chủ động ngắt kết nối, không tự kết nối lại. ESP_ERR_INVALID_STATE nếu chưa
 * init. */
esp_err_t net_wifi_disconnect(void);

/* ---- Quét mạng -----------------------------------------------------------
 */

#define NET_WIFI_SSID_MAX_LEN 32

/* Số mạng tối đa hiển thị sau khi quét (bỏ SSID ẩn và SSID trùng). */
#ifndef NET_WIFI_SCAN_MAX
#define NET_WIFI_SCAN_MAX 20
#endif
_Static_assert(NET_WIFI_SCAN_MAX > 0 && NET_WIFI_SCAN_MAX <= 64, "NET_WIFI_SCAN_MAX phải trong 1..64");

typedef struct {
    char ssid[NET_WIFI_SSID_MAX_LEN + 1]; /* luôn kết thúc NUL */
    int8_t rssi;                          /* dBm */
    uint8_t channel;                      /* kênh 2.4 GHz: 1..14 */
    uint8_t authmode;                     /* giá trị wifi_auth_mode_t */
    bool need_password;                   /* false với mạng mở / OWE */
    bool supported;                       /* false với Enterprise/WAPI/DPP: chưa hỗ trợ */
} net_wifi_ap_t;

/*
 * Quét các mạng Wi-Fi xung quanh (chặn ~2-4 giây).
 *   out  : mảng do NGƯỜI GỌI cấp, tối thiểu `max` phần tử.
 *   count: nhận số phần tử đã ghi vào out (0 nếu không thấy mạng nào).
 * Kết quả xếp theo RSSI giảm dần, đã bỏ SSID ẩn và SSID trùng (giữ AP mạnh nhất).
 * Bộ nhớ tạm dùng khi quét được module tự giải phóng trên mọi nhánh.
 * Không quét được khi đang CONNECTING (ESP_ERR_INVALID_STATE).
 */
esp_err_t net_wifi_scan(net_wifi_ap_t* out, uint16_t max, uint16_t* count);

/* ---- Trạng thái (an toàn khi gọi từ bất kỳ task nào) ------------------*/

bool net_wifi_is_connected(void);
net_wifi_state_t net_wifi_get_state(void);

/* Mã lý do của lần rớt kết nối gần nhất (wifi_err_reason_t), 0 nếu chưa có. */
uint8_t net_wifi_last_disconnect_reason(void);

/* Chuỗi hằng tĩnh, KHÔNG free(). Giá trị không hợp lệ trả "?" /
 * "UNKNOWN_REASON". */
const char* net_wifi_state_str(net_wifi_state_t state);
const char* net_wifi_reason_str(uint8_t reason);
/* Gợi ý nguyên nhân theo mã lý do (vd "SAI MẬT KHẨU"), "-" nếu không có. */
const char* net_wifi_reason_hint(uint8_t reason);
/* Tên chuẩn bảo mật, vd "WPA2-PSK". */
const char* net_wifi_authmode_str(uint8_t authmode);

#endif /* PRINT_PULSE_WIFI_H */
