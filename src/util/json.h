/*
 * Created by duytran on 12/10/26.
 *
 * util/json — build một JSON object phẳng {"k": v, ...} vào buffer do người
 * gọi cấp. Viết bằng C, không malloc.
 *
 * Hỗ trợ giá trị: chuỗi (được escape đúng chuẩn JSON: " \ và ký tự điều
 * khiển < 0x20; byte UTF-8 >= 0x80 giữ nguyên), số nguyên int64, bool, null.
 * Key cũng được escape. Không hỗ trợ object/array lồng nhau.
 *
 * Ví dụ:
 *     const util_json_field_t f[] = {
 *         UTIL_JSON_STR("input", "hello"),
 *         UTIL_JSON_INT("seq", 42),
 *     };
 *     char buf[128];
 *     size_t len = 0;
 *     if (util_json_build(buf, sizeof(buf), f, 2, &len) == ESP_OK) {
 *         // buf = {"input":"hello","seq":42}, len = strlen(buf)
 *     }
 *
 * Log (tag "util.json"): D khi build OK, E kèm lý do khi lỗi.
 * Luồng: thread-safe (không có trạng thái toàn cục).
 */

#ifndef PRINT_PULSE_UTIL_JSON_H
#define PRINT_PULSE_UTIL_JSON_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

typedef enum {
    UTIL_JSON_T_STR,  /* v.s: chuỗi NUL-terminated; NULL -> ghi null */
    UTIL_JSON_T_INT,  /* v.i */
    UTIL_JSON_T_BOOL, /* v.b */
    UTIL_JSON_T_NULL, /* không dùng v */
} util_json_type_t;

typedef struct {
    const char* key; /* không được NULL / rỗng */
    util_json_type_t type;
    union {
        const char* s;
        int64_t i;
        bool b;
    } v;
} util_json_field_t;

/* Tiện ích khởi tạo field. */
#define UTIL_JSON_STR(k, val)  {.key = (k), .type = UTIL_JSON_T_STR, .v.s = (val)}
#define UTIL_JSON_INT(k, val)  {.key = (k), .type = UTIL_JSON_T_INT, .v.i = (int64_t) (val)}
#define UTIL_JSON_BOOL(k, val) {.key = (k), .type = UTIL_JSON_T_BOOL, .v.b = (val)}
#define UTIL_JSON_NULL(k)      {.key = (k), .type = UTIL_JSON_T_NULL}

/*
 * Ghi {"key":value,...} vào buf (luôn kết thúc NUL nếu cap >= 1).
 *   buf, cap  : buffer đích; cap tính cả NUL.
 *   fields    : mảng field; được NULL nếu count = 0 (ra "{}").
 *   out_len   : có thể NULL; nhận strlen(buf) khi OK, 0 khi lỗi.
 * Trả về:
 *   ESP_OK               build xong
 *   ESP_ERR_INVALID_ARG  buf NULL / cap 0 / fields NULL khi count > 0 /
 *                        key NULL hoặc rỗng / type không hợp lệ
 *   ESP_ERR_INVALID_SIZE buf không đủ chỗ
 * Khi lỗi buf = "" (không để lại JSON dở dang).
 */
esp_err_t json_build(char* buf, size_t cap, const util_json_field_t* fields, size_t count, size_t* out_len);

#endif /* PRINT_PULSE_UTIL_JSON_H */
