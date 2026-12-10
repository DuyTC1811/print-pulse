/*
 * Created by duytran on 12/7/26.
 *
 * push/ingest — gửi dữ liệu lên server qua HTTPS POST. Viết bằng C.
 *
 * Định dạng body: text/plain, mỗi dòng một cặp "key=value\n" (không dùng
 * JSON). Ví dụ:
 *     dev=pp-01
 *     uptime_s=1234
 *     toner_k=87
 * Lý do: build bằng snprintf vào buffer cố định, không cần thư viện JSON,
 * không malloc, body nhỏ hơn (không có ngoặc, dấu nháy), server parse bằng
 * split('\n') rồi split('=', 1).
 *
 * Log (tag "push.ingest"): URL, số byte gửi, HTTP status, thời gian, một đoạn
 * response; mọi lỗi kèm esp_err_to_name / errno của TLS.
 *
 * Kết nối (gửi định kỳ ~5 s/lần):
 *   - Một esp_http_client được tạo ở push_ingest_init() và giữ tới
 *     push_ingest_deinit(). Kết nối TLS được GIỮ MỞ (HTTP keep-alive) và dùng
 *     lại cho các lần gửi sau -> không phải handshake TLS mỗi lần (~1-2 s,
 *     ~vài chục KB RAM tạm).
 *   - Server đóng kết nối (hết idle timeout, "Connection: close") hoặc Wi-Fi
 *     rớt: lần gửi trên kết nối cũ lỗi -> tự đóng và thử lại 1 lần với kết
 *     nối mới. Log ghi rõ conn=reused / conn=new.
 *
 * Bộ nhớ:
 *   - push_text_* chỉ ghi vào buffer do NGƯỜI GỌI cấp, không malloc.
 *   - Client (và socket TLS) được giải phóng bởi push_ingest_deinit(), hoặc
 *     tự giải phóng nếu init lỗi. Buffer response nằm trên stack.
 *
 * Luồng: KHÔNG thread-safe. Gọi init/send/deinit từ cùng một task.
 */

#ifndef PRINT_PULSE_INGEST_H
#define PRINT_PULSE_INGEST_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

/* ---- Cấu hình (override bằng -D trong build flags) ----------------*/

#ifndef PUSH_INGEST_URL
#define PUSH_INGEST_URL "https://demo-api.duytran-81811.workers.dev/"
#endif

/* Content-Type của body gửi đi. Endpoint hiện tại cần JSON. */
#ifndef PUSH_INGEST_CONTENT_TYPE
#define PUSH_INGEST_CONTENT_TYPE "application/json"
#endif

/* Timeout cho mỗi thao tác mạng (kết nối TLS, ghi, đọc). */
#ifndef PUSH_INGEST_TIMEOUT_MS
#define PUSH_INGEST_TIMEOUT_MS 5000
#endif

/* Số byte response tối đa được giữ lại để log (phần dư vẫn được đọc bỏ). */
#ifndef PUSH_INGEST_RESP_LOG_MAX
#define PUSH_INGEST_RESP_LOG_MAX 256
#endif

_Static_assert(PUSH_INGEST_TIMEOUT_MS > 0, "PUSH_INGEST_TIMEOUT_MS phải > 0");
_Static_assert(PUSH_INGEST_RESP_LOG_MAX >= 16 && PUSH_INGEST_RESP_LOG_MAX <= 1024,
               "PUSH_INGEST_RESP_LOG_MAX phải trong 16..1024 (nằm trên stack)");

/* ---- Builder body text "key=value\n" --------------------------------------
 */

typedef struct {
    char* buf;     /* do người gọi cấp, luôn kết thúc NUL */
    size_t cap;    /* kích thước buf (tính cả NUL) */
    size_t len;    /* số byte đã ghi (không tính NUL) */
    bool overflow; /* true nếu có dòng bị bỏ vì hết chỗ / key-value không hợp lệ */
} push_text_t;

/* Gắn buffer. cap phải >= 1. */
void push_text_init(push_text_t* text, char* buf, size_t cap);

/*
 * Thêm một dòng. key: [A-Za-z0-9_.-], 1..32 ký tự. value không được chứa
 * '\n' hoặc '\r'. Không đủ chỗ hoặc không hợp lệ: không ghi gì (buffer giữ
 * nguyên các dòng trước), log lỗi, đặt overflow = true, trả false.
 */
bool push_text_add_str(push_text_t* t, const char* key, const char* value);
bool push_text_add_int(push_text_t* t, const char* key, int64_t value);

/* ---- Vòng đời -------------------------------------------------------------
 */

/* Tạo http client (chưa kết nối; kết nối mở ở lần gửi đầu tiên).
 * Gọi lại khi đã init: log cảnh báo, trả ESP_OK. */
esp_err_t push_ingest_init(void);

/* Đóng kết nối và giải phóng client. Gọi khi chưa init: không làm gì. */
void push_ingest_deinit(void);

/* ---- Gửi ------------------------------------------------------------------
 */

/*
 * POST body (Content-Type = PUSH_INGEST_CONTENT_TYPE) tới PUSH_INGEST_URL, chặn
 * tới khi xong. Cần Wi-Fi đã có IP. Chứng chỉ server được xác minh bằng CA
 * bundle của ESP-IDF. body      : không được NULL; len = 0 được phép.
 *   out_status: có thể NULL; nhận HTTP status (0 nếu không tới được server).
 * Trả về:
 *   ESP_OK               server trả 2xx
 *   ESP_ERR_INVALID_ARG  body NULL
 *   ESP_ERR_INVALID_STATE chưa push_ingest_init() hoặc Wi-Fi chưa có IP
 *                        (trả ngay, không chờ timeout)
 *   ESP_ERR_INVALID_RESPONSE  server trả status không phải 2xx
 *   mã esp_err_t khác    lỗi kết nối / TLS / timeout (đã được log)
 */
esp_err_t push_ingest_send(const char* body, size_t len, int* out_status);

/* Tiện ích: gửi nội dung của builder. t->overflow -> ESP_ERR_INVALID_SIZE,
 * không gửi dữ liệu thiếu. */
esp_err_t push_ingest_send_text(const push_text_t* t, int* out_status);

#endif /* PRINT_PULSE_INGEST_H */
