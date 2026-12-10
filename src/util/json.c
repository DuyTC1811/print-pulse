//
// Created by duytran on 12/10/26.
//
// Build JSON object phẳng vào buffer cố định. Xem json.h.
//
// Quy ước log (tag "util.json"):
//   D  — build OK (số field, số byte)
//   E  — tham số sai / hết chỗ (kèm field gây lỗi)
//

#include "json.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"

static const char* TAG = "util.json";

// Con trỏ ghi có kiểm tra biên. ok = false ngay khi một lần ghi không vừa;
// các lần ghi sau đó không làm gì.
typedef struct {
    char* buf;
    size_t cap; // tính cả NUL
    size_t len;
    bool ok;
} writer_t;

static void put_raw(writer_t* w, const char* s, size_t n) {
    if (!w->ok) {
        return;
    }
    if (n >= w->cap - w->len) { // cần chừa 1 byte cho NUL
        w->ok = false;
        return;
    }
    memcpy(w->buf + w->len, s, n);
    w->len += n;
}

static void put_char(writer_t* w, const char c) {
    put_raw(w, &c, 1);
}

// Ghi chuỗi có ngoặc kép, escape theo RFC 8259.
static void put_string(writer_t* w, const char* s) {
    put_char(w, '"');
    for (auto p = (const unsigned char*) s; *p != '\0' && w->ok; p++) {
        const unsigned char c = *p;
        switch (c) {
            case '"':
                put_raw(w, "\\\"", 2);
                break;
            case '\\':
                put_raw(w, "\\\\", 2);
                break;
            case '\b':
                put_raw(w, "\\b", 2);
                break;
            case '\f':
                put_raw(w, "\\f", 2);
                break;
            case '\n':
                put_raw(w, "\\n", 2);
                break;
            case '\r':
                put_raw(w, "\\r", 2);
                break;
            case '\t':
                put_raw(w, "\\t", 2);
                break;
            default:
                if (c < 0x20) {
                    char esc[7];
                    snprintf(esc, sizeof(esc), "\\u%04x", (unsigned) c);
                    put_raw(w, esc, 6);
                } else {
                    put_char(w, (char) c);
                }
                break;
        }
    }
    put_char(w, '"');
}

esp_err_t util_json_build(char* buf, const size_t cap, const util_json_field_t* fields, const size_t count,
                          size_t* out_len) {
    if (out_len != NULL) {
        *out_len = 0;
    }
    if (buf == NULL || cap == 0) {
        ESP_LOGE(TAG, "build: buffer không hợp lệ (buf=%p, cap=%u)", (void*) buf, (unsigned) cap);
        return ESP_ERR_INVALID_ARG;
    }
    buf[0] = '\0';
    if (fields == NULL && count > 0) {
        ESP_LOGE(TAG, "build: fields == NULL nhưng count = %u", (unsigned) count);
        return ESP_ERR_INVALID_ARG;
    }

    writer_t w = {.buf = buf, .cap = cap, .len = 0, .ok = true};
    put_char(&w, '{');
    for (size_t i = 0; i < count && w.ok; i++) {
        const util_json_field_t* f = &fields[i];
        if (f->key == NULL || f->key[0] == '\0') {
            ESP_LOGE(TAG, "build: field #%u có key NULL / rỗng", (unsigned) i);
            buf[0] = '\0';
            return ESP_ERR_INVALID_ARG;
        }
        if (i > 0) {
            put_char(&w, ',');
        }
        put_string(&w, f->key);
        put_char(&w, ':');

        switch (f->type) {
            case UTIL_JSON_T_STR:
                if (f->v.s == NULL) {
                    put_raw(&w, "null", 4);
                } else {
                    put_string(&w, f->v.s);
                }
                break;
            case UTIL_JSON_T_INT: {
                char num[24]; // đủ cho INT64_MIN
                const int n = snprintf(num, sizeof(num), "%" PRId64, f->v.i);
                if (n < 0 || (size_t) n >= sizeof(num)) {
                    ESP_LOGE(TAG, "build: field '%s': format số thất bại (n=%d)", f->key, n);
                    buf[0] = '\0';
                    return ESP_FAIL;
                }
                put_raw(&w, num, (size_t) n);
                break;
            }
            case UTIL_JSON_T_BOOL:
                if (f->v.b) {
                    put_raw(&w, "true", 4);
                } else {
                    put_raw(&w, "false", 5);
                }
                break;
            case UTIL_JSON_T_NULL:
                put_raw(&w, "null", 4);
                break;
            default:
                ESP_LOGE(TAG, "build: field '%s' có type không hợp lệ (%d)", f->key, (int) f->type);
                buf[0] = '\0';
                return ESP_ERR_INVALID_ARG;
        }

        if (!w.ok) {
            ESP_LOGE(TAG, "build: hết chỗ ở field #%u '%s' (cap %u)", (unsigned) i, f->key, (unsigned) cap);
        }
    }
    put_char(&w, '}');

    if (!w.ok) {
        if (count == 0 || w.len < cap) {
            ESP_LOGE(TAG, "build: hết chỗ (cap %u, %u field)", (unsigned) cap, (unsigned) count);
        }
        buf[0] = '\0';
        return ESP_ERR_INVALID_SIZE;
    }
    buf[w.len] = '\0';
    if (out_len != NULL) {
        *out_len = w.len;
    }
    ESP_LOGD(TAG, "build OK: %u field, %u byte", (unsigned) count, (unsigned) w.len);
    return ESP_OK;
}
