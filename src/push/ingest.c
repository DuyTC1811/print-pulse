//
// Created by duytran on 12/7/26.
//
// Gửi dữ liệu dạng text "key=value\n" qua HTTPS POST. Xem ingest.h.
//
// Quy ước log (tag "push.ingest"):
//   I  — gửi thành công (status, số byte, thời gian)
//   W  — server trả status không phải 2xx, dòng text bị bỏ
//   E  — lỗi tạo client / kết nối / TLS / ghi / đọc
//   D  — nội dung body gửi đi và response nhận về (đã cắt ngắn)
//
// Tài nguyên: một esp_http_client_handle_t (s_client) sống từ
// push_ingest_init() tới push_ingest_deinit(); kết nối TLS được giữ mở giữa các
// lần gửi và bị đóng (client vẫn giữ) khi có lỗi / server không keep-alive /
// Wi-Fi mất IP. Buffer response nằm trên stack, không malloc.
//

#include "ingest.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "net/wifi.h"

static const char* TAG = "push.ingest";

#define KEY_MAX_LEN 32

void push_text_init(push_text_t* text, char* buf, const size_t cap) {
    if (text == NULL) {
        ESP_LOGE(TAG, "push_text_init: text == NULL");
        return;
    }
    text->buf = buf;
    text->cap = cap;
    text->len = 0;
    if (buf == NULL || cap == 0) {
        text->overflow = true;
        ESP_LOGE(TAG, "push_text_init: buffer không hợp lệ (buf=%p, cap=%u)", (void*) buf, (unsigned) cap);
        return;
    }
    text->overflow = false;
    buf[0] = '\0';
}

static bool key_valid(const char* key) {
    if (key == NULL) {
        return false;
    }
    size_t n = 0;
    for (const char* p = key; *p != '\0'; p++, n++) {
        const char c = *p;
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' ||
                        c == '.' || c == '-';
        if (!ok || n >= KEY_MAX_LEN) {
            return false;
        }
    }
    return n > 0;
}

bool push_text_add_str(push_text_t* t, const char* key, const char* value) {
    if (t == nullptr || t->buf == nullptr || t->cap == 0) {
        ESP_LOGE(TAG, "add '%s': builder chưa init", key ? key : "(null)");
        return false;
    }
    if (!key_valid(key)) {
        ESP_LOGE(TAG, "add: key không hợp lệ '%s' (cho phép [A-Za-z0-9_.-], 1..%d)", key ? key : "(null)", KEY_MAX_LEN);
        t->overflow = true;
        return false;
    }
    if (value == NULL) {
        value = "";
    }
    if (strpbrk(value, "\r\n") != NULL) {
        ESP_LOGE(TAG, "add '%s': value chứa xuống dòng, bỏ qua", key);
        t->overflow = true;
        return false;
    }

    const size_t room = t->cap - t->len;
    const int n = snprintf(t->buf + t->len, room, "%s=%s\n", key, value);
    if (n < 0 || (size_t) n >= room) {
        t->buf[t->len] = '\0'; // bỏ phần ghi dở, giữ nguyên các dòng trước
        ESP_LOGE(TAG, "add '%s': hết chỗ (cần %d, còn %u / cap %u)", key, n, (unsigned) room, (unsigned) t->cap);
        t->overflow = true;
        return false;
    }
    t->len += (size_t) n;
    return true;
}

bool push_text_add_int(push_text_t* t, const char* key, const int64_t value) {
    char num[24]; // đủ cho INT64_MIN
    snprintf(num, sizeof(num), "%" PRId64, value);
    return push_text_add_str(t, key, num);
}

// ---- Client dùng lại giữa các lần gửi

static esp_http_client_handle_t s_client = nullptr;
static uint32_t s_sent_ok = 0;  // số lần gửi 2xx
static uint32_t s_new_conn = 0; // số lần phải mở kết nối TLS mới

esp_err_t push_ingest_init(void) {
    if (s_client != NULL) {
        ESP_LOGW(TAG, "init: đã init rồi, bỏ qua");
        return ESP_OK;
    }
    const esp_http_client_config_t cfg = {
            .url = PUSH_INGEST_URL,
            .method = HTTP_METHOD_POST,
            .timeout_ms = PUSH_INGEST_TIMEOUT_MS,
            .disable_auto_redirect = true, // xác minh cert bằng CA bundle
            .crt_bundle_attach = esp_crt_bundle_attach,
            .keep_alive_enable = true, // TCP keep-alive: phát hiện socket chết khi idle
    };
    const esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (c == nullptr) {
        ESP_LOGE(TAG, "init: esp_http_client_init thất bại (URL sai hoặc hết RAM?)");
        return ESP_ERR_NO_MEM;
    }
    const esp_err_t err = esp_http_client_set_header(c, "Content-Type", PUSH_INGEST_CONTENT_TYPE);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "init: set_header thất bại: %s", esp_err_to_name(err));
        esp_err_t ce = esp_http_client_cleanup(c);
        if (ce != ESP_OK) {
            ESP_LOGE(TAG, "init: cleanup sau lỗi: %s", esp_err_to_name(ce));
        }
        return err;
    }
    s_client = c;
    s_sent_ok = 0;
    s_new_conn = 0;
    ESP_LOGI(TAG, "init OK: %s, timeout %d ms, keep-alive", PUSH_INGEST_URL, PUSH_INGEST_TIMEOUT_MS);
    return ESP_OK;
}

void push_ingest_deinit(void) {
    if (s_client == nullptr) {
        ESP_LOGD(TAG, "deinit: chưa init, bỏ qua");
        return;
    }
    esp_err_t err = esp_http_client_cleanup(s_client); // tự close kết nối
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "deinit: cleanup: %s", esp_err_to_name(err));
    }
    s_client = nullptr;
    ESP_LOGI(TAG, "deinit OK (đã gửi OK %" PRIu32 " lần, mở %" PRIu32 " kết nối TLS)", s_sent_ok, s_new_conn);
}

// Đóng kết nối hiện tại (giữ client) để lần sau mở kết nối mới.
static void drop_connection(const char* why) {
    ESP_LOGD(TAG, "đóng kết nối: %s", why);
    const esp_err_t err = esp_http_client_close(s_client);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_http_client_close: %s", esp_err_to_name(err));
    }
}

// Log lỗi TLS chi tiết (nếu có) sau khi một thao tác của client thất bại.
static void log_tls_error(void) {
    int tls_code = 0;
    int tls_flags = 0;
    esp_err_t e = esp_http_client_get_and_clear_last_tls_error(s_client, &tls_code, &tls_flags);
    if (e != ESP_OK || tls_code != 0 || tls_flags != 0) {
        ESP_LOGE(TAG, "  TLS: last_err=%s, tls_code=-0x%04x, cert_flags=0x%x", esp_err_to_name(e), (unsigned) -tls_code,
                 (unsigned) tls_flags);
    }
}

// Một lần request trên s_client. *status = 0 nếu không nhận được response.
// Trên mọi nhánh lỗi, kết nối đã bị đóng (client vẫn giữ để dùng lại).
static esp_err_t send_once(const char* body, const size_t len, const bool reused, int* status) {
    *status = 0;
    const char* conn = reused ? "reused" : "new";

    // reused: chỉ gửi header trên socket cũ. new: DNS + TCP + TLS handshake.
    const esp_err_t ret = esp_http_client_open(s_client, (int) len);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "open (conn=%s) thất bại: %s", conn, esp_err_to_name(ret));
        log_tls_error();
        drop_connection("open lỗi");
        return ret;
    }

    // write có thể ghi thiếu nên lặp tới khi đủ.
    size_t sent = 0;
    while (sent < len) {
        const int w = esp_http_client_write(s_client, body + sent, (int) (len - sent));
        if (w <= 0) {
            ESP_LOGE(TAG, "ghi body (conn=%s) thất bại sau %u/%u byte (ret=%d)", conn, (unsigned) sent, (unsigned) len,
                     w);
            log_tls_error();
            drop_connection("write lỗi");
            return ESP_FAIL;
        }
        sent += (size_t) w;
    }

    int64_t hdr = esp_http_client_fetch_headers(s_client);
    if (hdr < 0) {
        ESP_LOGE(TAG, "đọc header response (conn=%s) thất bại (ret=%" PRId64 ")", conn, hdr);
        log_tls_error();
        drop_connection("fetch_headers lỗi");
        return ESP_FAIL;
    }
    *status = esp_http_client_get_status_code(s_client);

    // Đọc HẾT response (bắt buộc để dùng lại kết nối). Giữ tối đa
    // PUSH_INGEST_RESP_LOG_MAX byte để log, phần dư đọc bỏ.
    char resp[PUSH_INGEST_RESP_LOG_MAX + 1];
    size_t kept = 0;
    size_t total = 0;
    bool read_err = false;
    for (;;) {
        char sink[64];
        bool keep = kept < PUSH_INGEST_RESP_LOG_MAX;
        char* dst = keep ? resp + kept : sink;
        int cap = keep ? (int) (PUSH_INGEST_RESP_LOG_MAX - kept) : (int) sizeof(sink);
        int r = esp_http_client_read(s_client, dst, cap);
        if (r < 0) {
            ESP_LOGW(TAG, "đọc response lỗi sau %u byte (ret=%d)", (unsigned) total, r);
            read_err = true;
            break;
        }
        if (r == 0) {
            break;
        }
        if (keep) {
            kept += (size_t) r;
        }
        total += (size_t) r;
    }
    resp[kept] = '\0';

    // Chỉ giữ kết nối nếu response đã đọc trọn và server đồng ý keep-alive.
    if (read_err || !esp_http_client_is_complete_data_received(s_client)) {
        drop_connection("response chưa đọc trọn");
    } else if (!esp_http_client_is_persistent_connection(s_client)) {
        drop_connection("server không keep-alive");
    }

    if (*status >= 200 && *status < 300) {
        ESP_LOGD(TAG, "response (%u/%u byte):\n%s", (unsigned) kept, (unsigned) total, resp);
        return ESP_OK;
    }
    ESP_LOGW(TAG, "<<< HTTP %d (conn=%s), RESPONSE (%u/%u byte):\n%s", *status, conn, (unsigned) kept,
             (unsigned) total, resp);
    return ESP_ERR_INVALID_RESPONSE;
}

esp_err_t push_ingest_send(const char* body, const size_t len, int* out_status) {
    int status = 0;
    if (out_status != nullptr) {
        *out_status = 0;
    }
    if (body == nullptr) {
        ESP_LOGE(TAG, "send: body == NULL");
        return ESP_ERR_INVALID_ARG;
    }
    if (len > INT32_MAX) {
        ESP_LOGE(TAG, "send: body quá lớn (%u byte)", (unsigned) len);
        return ESP_ERR_INVALID_ARG;
    }
    if (s_client == nullptr) {
        ESP_LOGE(TAG, "send: chưa gọi push_ingest_init()");
        return ESP_ERR_INVALID_STATE;
    }
    if (!net_wifi_is_connected()) {
        ESP_LOGW(TAG, "send: Wi-Fi chưa có IP (state=%s), bỏ qua lần gửi này",
                 net_wifi_state_str(net_wifi_get_state()));
        drop_connection("Wi-Fi mất IP"); // socket cũ chắc chắn đã chết
        return ESP_ERR_INVALID_STATE;
    }

    const int64_t t0 = esp_timer_get_time();
    ESP_LOGD(TAG, "POST %u byte:\n%.*s", (unsigned) len, (int) len, body);

    bool reused = esp_http_client_get_state(s_client) >= HTTP_STATE_CONNECTED;
    if (!reused) {
        s_new_conn++;
    }
    esp_err_t ret = send_once(body, len, reused, &status);

    // Kết nối cũ có thể đã bị server đóng khi idle: thử lại 1 lần với kết nối
    // mới. Chỉ thử lại khi chưa nhận được response (status == 0) để không gửi
    // trùng dữ liệu mà server đã nhận.
    if (ret != ESP_OK && status == 0 && reused) {
        ESP_LOGW(TAG, "kết nối cũ không dùng được (%s), thử lại với kết nối mới", esp_err_to_name(ret));
        reused = false;
        s_new_conn++;
        ret = send_once(body, len, false, &status);
    }

    const int64_t ms = (esp_timer_get_time() - t0) / 1000;
    if (ret == ESP_OK) {
        s_sent_ok++;
        ESP_LOGI(TAG, "OK #%" PRIu32 ": HTTP %d, %u byte, %" PRId64 " ms, conn=%s", s_sent_ok, status, (unsigned) len,
                 ms, reused ? "reused" : "new");
    } else {
        ESP_LOGE(TAG, "gửi thất bại sau %" PRId64 " ms: %s (HTTP %d)", ms, esp_err_to_name(ret), status);
    }
    if (out_status != nullptr) {
        *out_status = status;
    }
    return ret;
}

esp_err_t push_ingest_send_text(const push_text_t* t, int* out_status) {
    if (out_status != nullptr) {
        *out_status = 0;
    }
    if (t == nullptr || t->buf == nullptr) {
        ESP_LOGE(TAG, "send_text: builder NULL / chưa init");
        return ESP_ERR_INVALID_ARG;
    }
    if (t->overflow) {
        ESP_LOGE(TAG, "send_text: builder có dòng bị bỏ (overflow), không gửi dữ "
                      "liệu thiếu");
        return ESP_ERR_INVALID_SIZE;
    }
    return push_ingest_send(t->buf, t->len, out_status);
}
