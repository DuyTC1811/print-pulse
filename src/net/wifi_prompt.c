/*
 * net/wifi_prompt — chọn Wi-Fi tương tác qua UART console. Xem wifi_prompt.h.
 *
 * Bộ nhớ / tài nguyên:
 *   - Danh sách mạng: calloc một lần, free tại nhãn `out` (mọi nhánh thoát).
 *   - UART / USB-Serial-JTAG driver: chỉ gỡ driver nào chính module này cài.
 *   - Mật khẩu: buffer trên stack, xoá bằng secure_wipe() sau mỗi lần dùng
 *     và trước khi thoát.
 */

#include "wifi_prompt.h"

#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "sdkconfig.h"
#include "wifi.h"

#include "freertos/FreeRTOS.h"

/* Nhận phím từ cả 2 cổng của DevKitC-1: cổng "UART" (cầu USB-UART, thường là
 * /dev/ttyUSB0) và cổng "USB" (USB-Serial-JTAG gắn sẵn trong chip, /dev/ttyACM0).
 * Cổng nào có dữ liệu trước thì đọc cổng đó. */
#if CONFIG_ESP_CONSOLE_UART
#include "driver/uart.h"
#define UI_HAS_UART 1
#define UI_UART     ((uart_port_t) CONFIG_ESP_CONSOLE_UART_NUM)
#else
#define UI_HAS_UART 0
#endif

#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG_ENABLED
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#define UI_HAS_USJ 1
#else
#define UI_HAS_USJ 0
#endif

#define UI_HAS_INPUT (UI_HAS_UART || UI_HAS_USJ)

static const char* TAG = "net.wifi.ui";

#define UI_RX_BUF_SIZE 256 /* > UART_HW_FIFO_LEN (128) theo yêu cầu driver */
#define UI_POLL_MS     20  /* thời gian chờ mỗi cổng khi luân phiên đọc */
#define UI_CMD_MAX     8   /* lệnh: số thứ tự / r / q */
#define UI_PASS_MIN    8
#define UI_PASS_MAX    64
#define UI_PASS_BUF    (UI_PASS_MAX + 2) /* +1 để phát hiện quá dài, +1 NUL */

typedef enum {
    LINE_OK = 0,
    LINE_ERR = -1,
} line_status_t;

/* memset thường có thể bị compiler bỏ qua khi buffer không dùng nữa. */
static void secure_wipe(void* p, size_t n) {
    volatile uint8_t* v = (volatile uint8_t*) p;
    while (n--) {
        *v++ = 0;
    }
}

static void ui_flush(void) {
    fflush(stdout);
}

#if UI_HAS_INPUT

/* ---- Lớp nhập liệu: mở / đọc / đóng các cổng console --------------------- */

#if UI_HAS_UART
static bool s_uart_open = false;
static bool s_uart_installed_here = false;
#endif
#if UI_HAS_USJ
static bool s_usj_open = false;
static bool s_usj_installed_here = false;
#endif

static void ui_input_close(void) {
#if UI_HAS_UART
    if (s_uart_installed_here) {
        esp_err_t e = uart_driver_delete(UI_UART);
        if (e != ESP_OK) {
            ESP_LOGW(TAG, "uart_driver_delete thất bại: %s", esp_err_to_name(e));
        } else {
            ESP_LOGD(TAG, "Đã gỡ UART driver");
        }
    }
    s_uart_installed_here = false;
    s_uart_open = false;
#endif
#if UI_HAS_USJ
    if (s_usj_installed_here) {
        fflush(stdout);
        usb_serial_jtag_vfs_use_nonblocking(); /* trả console về chế độ cũ trước */
        esp_err_t e = usb_serial_jtag_driver_uninstall();
        if (e != ESP_OK) {
            ESP_LOGW(TAG, "usb_serial_jtag_driver_uninstall thất bại: %s", esp_err_to_name(e));
        } else {
            ESP_LOGD(TAG, "Đã gỡ USB-Serial-JTAG driver");
        }
    }
    s_usj_installed_here = false;
    s_usj_open = false;
#endif
}

/* Mở được ít nhất 1 cổng là OK; cổng nào lỗi thì log cảnh báo và bỏ qua. */
static esp_err_t ui_input_open(void) {
    esp_err_t last_err = ESP_ERR_NOT_SUPPORTED;
#if UI_HAS_UART
    if (uart_is_driver_installed(UI_UART)) {
        s_uart_open = true;
    } else {
        esp_err_t e = uart_driver_install(UI_UART, UI_RX_BUF_SIZE, 0, 0, nullptr, 0);
        if (e == ESP_OK) {
            s_uart_open = s_uart_installed_here = true;
            ESP_LOGD(TAG, "Đã cài UART driver cho UART%d", (int) UI_UART);
        } else {
            ESP_LOGW(TAG, "Không mở được UART%d: %s (0x%x)", (int) UI_UART, esp_err_to_name(e), e);
            last_err = e;
        }
    }
    if (s_uart_open) {
        uart_flush_input(UI_UART); /* bỏ rác còn trong bộ đệm */
    }
#endif
#if UI_HAS_USJ
    if (usb_serial_jtag_is_driver_installed()) {
        s_usj_open = true;
    } else {
        auto cfg = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
        const esp_err_t e = usb_serial_jtag_driver_install(&cfg);
        if (e == ESP_OK) {
            fflush(stdout);
            /* Cho console ghi qua driver để không tranh FIFO với driver. */
            usb_serial_jtag_vfs_use_driver();
            s_usj_open = s_usj_installed_here = true;
            ESP_LOGD(TAG, "Đã cài USB-Serial-JTAG driver");
        } else {
            ESP_LOGW(TAG, "Không mở được USB-Serial-JTAG: %s (0x%x)", esp_err_to_name(e), e);
            last_err = e;
        }
    }
#endif

    /* Tính chuỗi trước khi log: không đặt #if bên trong đối số của macro
     * ESP_LOGI (hành vi không xác định theo C11 6.10.3p11). */
    const char* uart_name = "";
    const char* usj_name = "";
#if UI_HAS_UART
    if (s_uart_open) {
        uart_name = " UART";
    }
#endif
#if UI_HAS_USJ
    if (s_usj_open) {
        usj_name = " USB-Serial-JTAG";
    }
#endif
    if (uart_name[0] == '\0' && usj_name[0] == '\0') {
        ESP_LOGE(TAG, "Không mở được cổng nhập liệu nào: %s", esp_err_to_name(last_err));
        return last_err;
    }
    ESP_LOGI(TAG, "Nhận phím từ:%s%s", uart_name, usj_name);
    return ESP_OK;
}

/* Chặn tới khi có 1 ký tự từ bất kỳ cổng nào. Trả false nếu lỗi đọc. */
static bool ui_read_char(uint8_t* c) {
    for (;;) {
#if UI_HAS_UART
        if (s_uart_open) {
            int n = uart_read_bytes(UI_UART, c, 1, pdMS_TO_TICKS(UI_POLL_MS));
            if (n > 0) {
                return true;
            }
            if (n < 0) {
                ESP_LOGE(TAG, "uart_read_bytes lỗi (%d)", n);
                return false;
            }
        }
#endif
#if UI_HAS_USJ
        if (s_usj_open) {
            const int n = usb_serial_jtag_read_bytes(c, 1, pdMS_TO_TICKS(UI_POLL_MS));
            if (n > 0) {
                return true;
            }
            if (n < 0) {
                ESP_LOGE(TAG, "usb_serial_jtag_read_bytes lỗi (%d)", n);
                return false;
            }
        }
#endif
    }
}

/*
 * Đọc 1 dòng từ console, tự echo (mask=true thì echo '*').
 * Hỗ trợ Backspace/Delete; CR, LF hoặc CRLF đều kết thúc dòng.
 * Ký tự vượt quá cap-1 bị bỏ qua (không tràn buffer).
 */
static line_status_t read_line(char* buf, const size_t cap, const bool mask, size_t* out_len) {
    static bool s_prev_cr = false; /* nuốt LF ngay sau CR (CRLF) */
    size_t len = 0;
    *out_len = 0;
    if (cap == 0) {
        return LINE_ERR;
    }
    buf[0] = '\0';

    for (;;) {
        uint8_t c = 0;
        if (!ui_read_char(&c)) {
            buf[len] = '\0';
            return LINE_ERR;
        }

        if (c == '\n' && s_prev_cr) {
            s_prev_cr = false;
            continue;
        }
        s_prev_cr = (c == '\r');

        if (c == '\r' || c == '\n') {
            buf[len] = '\0';
            *out_len = len;
            printf("\n");
            ui_flush();
            return LINE_OK;
        }
        if (c == 0x08 || c == 0x7F) { /* Backspace / Delete */
            if (len > 0) {
                --len;
                printf("\b \b");
                ui_flush();
            }
            continue;
        }
        if (c < 0x20) {
            continue; /* bỏ ký tự điều khiển khác */
        }
        if (len + 1 >= cap) {
            continue; /* đầy: bỏ qua, không tràn */
        }

        buf[len++] = (char) c;
        putchar(mask ? '*' : (int) c);
        ui_flush();
    }
}

static const char* signal_bars(int8_t rssi) {
    if (rssi >= -55) {
        return "████";
    }
    if (rssi >= -67) {
        return "███░";
    }
    if (rssi >= -75) {
        return "██░░";
    }
    if (rssi >= -85) {
        return "█░░░";
    }
    return "░░░░";
}

/* In chuỗi UTF-8 rồi đệm khoảng trắng cho đủ `width` ký tự (đếm theo ký tự,
 * không theo byte, để tên có dấu như "Bống" không làm lệch cột). */
static void print_padded(const char* str, int width) {
    int chars = 0;
    for (const unsigned char* p = (const unsigned char*) str; *p; ++p) {
        if ((*p & 0xC0) != 0x80) {
            ++chars; /* bỏ qua byte nối của UTF-8 */
        }
    }
    fputs(str, stdout);
    for (; chars < width; ++chars) {
        putchar(' ');
    }
}

static void print_list(const net_wifi_ap_t* aps, const uint16_t count) {
    printf("\n===================== Wi-Fi bắt được: %u mạng =====================\n", count);
    printf(" #   SSID                             Sóng  RSSI  Kênh Bảo mật\n");
    for (uint16_t i = 0; i < count; ++i) {
        const net_wifi_ap_t* a = &aps[i];
        printf(" %-3u ", i + 1);
        print_padded(a->ssid, 32);
        printf(" %s  %4d  %-4u %s%s\n", signal_bars(a->rssi), a->rssi, a->channel, net_wifi_authmode_str(a->authmode),
               !a->supported      ? "  (không hỗ trợ)"
               : a->need_password ? "  [cần pass]"
                                  : "  [mở]");
    }
    printf("====================================================================\n");
    ui_flush();
}

/*
 * Hỏi mật khẩu. Trả về:
 *   LINE_OK + *len > 0 : có mật khẩu hợp lệ
 *   LINE_OK + *len == 0: người dùng bỏ trống -> quay lại danh sách
 *   LINE_ERR           : lỗi UART
 */
static line_status_t ask_password(const char* ssid, char* pass, size_t cap, size_t* len) {
    for (;;) {
        printf("Mật khẩu cho \"%s\" (Enter trống để quay lại danh sách): ", ssid);
        ui_flush();
        if (read_line(pass, cap, true, len) != LINE_OK) {
            return LINE_ERR;
        }
        if (*len == 0) {
            ESP_LOGI(TAG, "Bỏ qua nhập mật khẩu cho \"%s\", quay lại danh sách", ssid);
            return LINE_OK;
        }
        if (*len < UI_PASS_MIN || *len > UI_PASS_MAX) {
            ESP_LOGW(TAG, "Mật khẩu dài %u ký tự, yêu cầu %d..%d — nhập lại", (unsigned) *len, UI_PASS_MIN,
                     UI_PASS_MAX);
            printf("  -> Mật khẩu phải dài %d..%d ký tự.\n", UI_PASS_MIN, UI_PASS_MAX);
            secure_wipe(pass, cap);
            continue;
        }
        return LINE_OK;
    }
}

/* Parse số thứ tự 1..count. Trả -1 nếu không hợp lệ. */
static int parse_index(const char* s, uint16_t count) {
    char* end = nullptr;
    long v = strtol(s, &end, 10);
    if (end == s || *end != '\0' || v < 1 || v > count) {
        return -1;
    }
    return (int) (v - 1);
}

esp_err_t net_wifi_prompt_connect(uint32_t timeout_ms) {
    if (net_wifi_get_state() == NET_WIFI_STATE_UNINIT) {
        ESP_LOGE(TAG, "net_wifi_prompt_connect() gọi trước net_wifi_init()");
        return ESP_ERR_INVALID_STATE;
    }
    if (net_wifi_is_connected()) {
        ESP_LOGI(TAG, "Đã kết nối sẵn, không cần chọn mạng");
        return ESP_OK;
    }

    esp_err_t result = ESP_FAIL;
    net_wifi_ap_t* aps = nullptr;
    uint16_t count = 0;
    char cmd[UI_CMD_MAX];
    char pass[UI_PASS_BUF];
    size_t len = 0;
    memset(pass, 0, sizeof(pass));

    esp_err_t oe = ui_input_open();
    if (oe != ESP_OK) {
        ui_input_close(); /* dọn phần đã mở (nếu có) */
        return oe;
    }

    aps = calloc(NET_WIFI_SCAN_MAX, sizeof(*aps));
    if (!aps) {
        ESP_LOGE(TAG, "Không cấp phát được %u bytes cho danh sách mạng", (unsigned) (NET_WIFI_SCAN_MAX * sizeof(*aps)));
        result = ESP_ERR_NO_MEM;
        goto out;
    }

    ESP_LOGI(TAG, "Bắt đầu chọn Wi-Fi tương tác (timeout mỗi lần kết nối: %" PRIu32 " ms)", timeout_ms);

    for (;;) {
        /* ---- 1. Quét ---- */
        esp_err_t e = net_wifi_scan(aps, NET_WIFI_SCAN_MAX, &count);
        if (e != ESP_OK) {
            ESP_LOGE(TAG, "Quét thất bại: %s", esp_err_to_name(e));
            count = 0;
        }
        if (count == 0) {
            printf("\nKhông thấy mạng Wi-Fi nào. Enter để quét lại, 'q' để thoát: ");
            ui_flush();
            if (read_line(cmd, sizeof(cmd), false, &len) != LINE_OK) {
                result = ESP_FAIL;
                goto out;
            }
            if (len == 1 && (cmd[0] == 'q' || cmd[0] == 'Q')) {
                ESP_LOGW(TAG, "Người dùng thoát, chưa kết nối Wi-Fi");
                result = ESP_ERR_NOT_FINISHED;
                goto out;
            }
            continue;
        }
        print_list(aps, count);

        /* ---- 2. Chọn mạng ---- */
        int idx = -1;
        bool rescan = false;
        while (idx < 0 && !rescan) {
            printf("Chọn số thứ tự (1-%u), 'r' quét lại, 'q' thoát: ", count);
            ui_flush();
            if (read_line(cmd, sizeof(cmd), false, &len) != LINE_OK) {
                result = ESP_FAIL;
                goto out;
            }
            if (len == 0) {
                continue;
            }
            if (len == 1 && (cmd[0] == 'r' || cmd[0] == 'R')) {
                ESP_LOGI(TAG, "Người dùng yêu cầu quét lại");
                rescan = true;
                break;
            }
            if (len == 1 && (cmd[0] == 'q' || cmd[0] == 'Q')) {
                ESP_LOGW(TAG, "Người dùng thoát, chưa kết nối Wi-Fi");
                result = ESP_ERR_NOT_FINISHED;
                goto out;
            }
            idx = parse_index(cmd, count);
            if (idx < 0) {
                ESP_LOGW(TAG, "Lựa chọn không hợp lệ: \"%s\"", cmd);
                printf("  -> Không hợp lệ, nhập số từ 1 đến %u.\n", count);
                continue;
            }
            if (!aps[idx].supported) {
                ESP_LOGW(TAG, "Chọn \"%s\" (%s): chuẩn bảo mật chưa hỗ trợ", aps[idx].ssid,
                         net_wifi_authmode_str(aps[idx].authmode));
                printf("  -> \"%s\" dùng %s, chưa hỗ trợ. Chọn mạng khác.\n", aps[idx].ssid,
                       net_wifi_authmode_str(aps[idx].authmode));
                idx = -1;
            }
        }
        if (rescan) {
            continue;
        }

        /* Copy AP ra biến cục bộ: danh sách sẽ bị ghi đè khi quét lại. */
        net_wifi_ap_t ap = aps[idx];
        ESP_LOGI(TAG, "Người dùng chọn #%d \"%s\" (rssi=%d kênh=%u %s)", idx + 1, ap.ssid, ap.rssi, ap.channel,
                 net_wifi_authmode_str(ap.authmode));

        /* ---- 3 + 4. Mật khẩu & kết nối (lặp lại nếu sai mật khẩu) ---- */
        for (;;) {
            len = 0;
            if (ap.need_password) {
                if (ask_password(ap.ssid, pass, sizeof(pass), &len) != LINE_OK) {
                    result = ESP_FAIL;
                    goto out;
                }
                if (len == 0) {
                    break; /* quay lại danh sách */
                }
            }

            printf("Đang kết nối tới \"%s\"...\n", ap.ssid);
            ui_flush();
            e = net_wifi_connect(ap.ssid, ap.need_password ? pass : "", timeout_ms);
            secure_wipe(pass, sizeof(pass)); /* không giữ mật khẩu lâu hơn cần */

            if (e == ESP_OK) {
                ESP_LOGI(TAG, "Kết nối tương tác THÀNH CÔNG tới \"%s\"", ap.ssid);
                printf(">>> Đã kết nối \"%s\" thành công.\n", ap.ssid);
                ui_flush();
                result = ESP_OK;
                goto out;
            }

            uint8_t reason = net_wifi_last_disconnect_reason();
            ESP_LOGE(TAG,
                     "Kết nối tương tác THẤT BẠI tới \"%s\": %s, lý do=%u (%s) "
                     "— gợi ý: %s",
                     ap.ssid, esp_err_to_name(e), reason, net_wifi_reason_str(reason), net_wifi_reason_hint(reason));
            printf(">>> Không kết nối được \"%s\": %s\n    Gợi ý: %s\n", ap.ssid, net_wifi_reason_str(reason),
                   net_wifi_reason_hint(reason));
            ui_flush();

            /* Dừng việc thử lại trong nền trước khi cho người dùng chọn tiếp. */
            if (net_wifi_get_state() == NET_WIFI_STATE_CONNECTING) {
                esp_err_t de = net_wifi_disconnect();
                if (de != ESP_OK) {
                    ESP_LOGE(TAG, "Không dừng được kết nối nền: %s", esp_err_to_name(de));
                }
            }

            if (!ap.need_password) {
                break; /* mạng mở: quay lại danh sách */
            }
            /* mạng có mật khẩu: hỏi lại mật khẩu (Enter trống để về danh sách) */
        }
    }

out:
    secure_wipe(pass, sizeof(pass));
    free(aps); /* free(NULL) an toàn */
    aps = nullptr;
    ui_input_close();
    ESP_LOGI(TAG, "Kết thúc chọn Wi-Fi: %s", esp_err_to_name(result));
    return result;
}

#else /* !UI_HAS_INPUT */

esp_err_t net_wifi_prompt_connect(uint32_t timeout_ms) {
    (void) timeout_ms;
    ESP_LOGE(TAG, "Console không phải UART hay USB-Serial-JTAG, "
                  "không nhập được từ bàn phím");
    return ESP_ERR_NOT_SUPPORTED;
}

#endif /* UI_HAS_INPUT */
