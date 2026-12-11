//
// Created by duytran on 12/11/26.
//
// LED trạng thái WS2812 qua RMT. Xem status_led.h.
//
// Quy ước log (tag "ui.led"):
//   I  — init / deinit OK
//   W  — gọi init lại, gọi khi chưa init
//   E  — lỗi tạo kênh / encoder / gửi màu (kèm esp_err_to_name)
//   D  — từng lần nháy
//
// Giao thức WS2812: 24 bit/LED theo thứ tự G-R-B, MSB trước.
//   bit 0: cao 0.3 us, thấp 0.9 us
//   bit 1: cao 0.9 us, thấp 0.3 us
//   reset: giữ mức thấp > 50 us để LED chốt màu.
//
// Mức nghỉ của đường data (STATUS_LED_IDLE_HIGH):
//   Trên board này đèn đỏ cạnh chân 18 nối vào đường GPIO48: sáng khi GPIO48
//   ở mức CAO (firmware không đụng GPIO48 thì nó cao sẵn). Để giữ đèn đỏ đó,
//   lúc nghỉ đường data được giữ CAO. Mỗi lần gửi màu là một chuỗi:
//     [thấp RESET_US] + 24 bit + [thấp RESET_US] -> về cao
//   Đoạn thấp đầu kết thúc "bit dở" sinh ra do đường data đang cao (WS2812
//   bỏ bit dở khi gặp reset); đoạn thấp cuối để LED chốt màu.
//

#include "status_led.h"

#include <inttypes.h>

#include "driver/rmt_encoder.h"
#include "driver/rmt_tx.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char* TAG = "ui.led";

#define RMT_RESOLUTION_HZ  10000000 // 10 MHz: 1 tick = 0.1 us
#define TX_DONE_TIMEOUT_MS 100
#define RESET_US           300 // > 50 us (WS2812) và > 280 us (WS2812B đời mới)

// Một symbol RMT giữ mức thấp RESET_US (chia đôi cho 2 nửa của symbol).
static const rmt_symbol_word_t RESET_SYMBOL = {
        .level0 = 0,
        .duration0 = (RMT_RESOLUTION_HZ / 1000000) * RESET_US / 2,
        .level1 = 0,
        .duration1 = (RMT_RESOLUTION_HZ / 1000000) * RESET_US / 2,
};
_Static_assert((RMT_RESOLUTION_HZ / 1000000) * RESET_US / 2 < 32768, "RESET_US quá dài cho 1 symbol RMT");

static rmt_channel_handle_t s_chan = nullptr;
static rmt_encoder_handle_t s_encoder = nullptr;
static rmt_encoder_handle_t s_reset_encoder = nullptr; // copy encoder cho RESET_SYMBOL
static bool s_enabled = false;

// Giải phóng mọi thứ đã tạo (an toàn khi tạo dở). Handle được đặt về NULL.
static void release_all(void) {
    if (s_enabled) {
        const esp_err_t err = rmt_disable(s_chan);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "rmt_disable: %s", esp_err_to_name(err));
        }
        s_enabled = false;
    }
    if (s_reset_encoder != nullptr) {
        const esp_err_t err = rmt_del_encoder(s_reset_encoder);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "rmt_del_encoder (reset): %s", esp_err_to_name(err));
        }
        s_reset_encoder = nullptr;
    }
    if (s_encoder != nullptr) {
        const esp_err_t err = rmt_del_encoder(s_encoder);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "rmt_del_encoder: %s", esp_err_to_name(err));
        }
        s_encoder = nullptr;
    }
    if (s_chan != nullptr) {
        const esp_err_t err = rmt_del_channel(s_chan);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "rmt_del_channel: %s", esp_err_to_name(err));
        }
        s_chan = nullptr;
    }
}

esp_err_t status_led_init(void) {
    if (s_chan != nullptr) {
        ESP_LOGW(TAG, "init: đã init rồi, bỏ qua");
        return ESP_OK;
    }

    const rmt_tx_channel_config_t chan_cfg = {
            .gpio_num = STATUS_LED_GPIO,
            .clk_src = RMT_CLK_SRC_DEFAULT,
            .resolution_hz = RMT_RESOLUTION_HZ,
            .mem_block_symbols = 64,
            .trans_queue_depth = 4,
            .flags.init_level = STATUS_LED_IDLE_HIGH ? 1 : 0,
    };
    esp_err_t err = rmt_new_tx_channel(&chan_cfg, &s_chan);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "init: rmt_new_tx_channel (GPIO%d) thất bại: %s", STATUS_LED_GPIO, esp_err_to_name(err));
        s_chan = nullptr;
        goto fail;
    }

    const rmt_bytes_encoder_config_t enc_cfg = {
            .bit0 = {.level0 = 1, .duration0 = 3, .level1 = 0, .duration1 = 9},
            .bit1 = {.level0 = 1, .duration0 = 9, .level1 = 0, .duration1 = 3},
            .flags.msb_first = 1,
    };
    err = rmt_new_bytes_encoder(&enc_cfg, &s_encoder);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "init: rmt_new_bytes_encoder thất bại: %s", esp_err_to_name(err));
        s_encoder = nullptr;
        goto fail;
    }

    const rmt_copy_encoder_config_t copy_cfg = {};
    err = rmt_new_copy_encoder(&copy_cfg, &s_reset_encoder);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "init: rmt_new_copy_encoder thất bại: %s", esp_err_to_name(err));
        s_reset_encoder = nullptr;
        goto fail;
    }

    err = rmt_enable(s_chan);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "init: rmt_enable thất bại: %s", esp_err_to_name(err));
        goto fail;
    }
    s_enabled = true;

    err = status_led_off();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "init: tắt LED ban đầu thất bại: %s", esp_err_to_name(err));
        goto fail;
    }

    ESP_LOGI(TAG, "init OK: WS2812 trên GPIO%d, độ sáng %d/255, mức nghỉ %s", STATUS_LED_GPIO, STATUS_LED_BRIGHTNESS,
             STATUS_LED_IDLE_HIGH ? "CAO" : "THẤP");
    return ESP_OK;

fail:
    release_all();
    return err;
}

void status_led_deinit(void) {
    if (s_chan == nullptr) {
        ESP_LOGD(TAG, "deinit: chưa init, bỏ qua");
        return;
    }
    const esp_err_t err = status_led_off();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "deinit: tắt LED thất bại: %s", esp_err_to_name(err));
    }
    release_all();
    ESP_LOGI(TAG, "deinit OK");
}

static uint8_t scale(const uint8_t v) {
    return (uint8_t) ((uint32_t) v * STATUS_LED_BRIGHTNESS / 255U);
}

esp_err_t status_led_set(const uint8_t r, const uint8_t g, const uint8_t b) {
    if (s_chan == nullptr || !s_enabled) {
        ESP_LOGW(TAG, "set: chưa init");
        return ESP_ERR_INVALID_STATE;
    }
    // Buffer phải sống tới khi gửi xong -> chờ tx done trước khi return.
    const uint8_t grb[3] = {scale(g), scale(r), scale(b)};
    const rmt_transmit_config_t low_cfg = {.loop_count = 0, .flags.eot_level = 0};
    const rmt_transmit_config_t end_cfg = {.loop_count = 0, .flags.eot_level = STATUS_LED_IDLE_HIGH ? 1 : 0};

    // Kéo thấp trước (kết thúc bit dở do đường đang cao) -> dữ liệu -> reset
    // để chốt màu, rồi trả đường về mức nghỉ.
    esp_err_t err = ESP_OK;
    if (STATUS_LED_IDLE_HIGH) {
        err = rmt_transmit(s_chan, s_reset_encoder, &RESET_SYMBOL, sizeof(RESET_SYMBOL), &low_cfg);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "set(%u,%u,%u): gửi reset đầu thất bại: %s", r, g, b, esp_err_to_name(err));
            goto wait;
        }
    }
    err = rmt_transmit(s_chan, s_encoder, grb, sizeof(grb), &low_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "set(%u,%u,%u): gửi dữ liệu thất bại: %s", r, g, b, esp_err_to_name(err));
        goto wait;
    }
    err = rmt_transmit(s_chan, s_reset_encoder, &RESET_SYMBOL, sizeof(RESET_SYMBOL), &end_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "set(%u,%u,%u): gửi reset cuối thất bại: %s", r, g, b, esp_err_to_name(err));
    }

wait:;
    // Luôn chờ các phần đã xếp hàng gửi xong: grb nằm trên stack.
    const esp_err_t werr = rmt_tx_wait_all_done(s_chan, TX_DONE_TIMEOUT_MS);
    if (werr != ESP_OK) {
        ESP_LOGE(TAG, "set(%u,%u,%u): chờ gửi xong thất bại: %s", r, g, b, esp_err_to_name(werr));
        return err != ESP_OK ? err : werr;
    }
    return err;
}

esp_err_t status_led_off(void) {
    return status_led_set(0, 0, 0);
}

esp_err_t status_led_blink(uint8_t r, uint8_t g, uint8_t b, uint32_t times, uint32_t on_ms, uint32_t off_ms) {
    ESP_LOGD(TAG, "blink (%u,%u,%u) x%" PRIu32 ", on %" PRIu32 " ms / off %" PRIu32 " ms", r, g, b, times, on_ms,
             off_ms);
    for (uint32_t i = 0; i < times; i++) {
        esp_err_t err = status_led_set(r, g, b);
        if (err != ESP_OK) {
            return err; // đã log trong status_led_set
        }
        vTaskDelay(pdMS_TO_TICKS(on_ms));

        err = status_led_off();
        if (err != ESP_OK) {
            return err;
        }
        if (i + 1 < times) {
            vTaskDelay(pdMS_TO_TICKS(off_ms));
        }
    }
    return ESP_OK;
}

esp_err_t status_led_signal_ok(void) {
    return status_led_blink(0, 255, 0, 1, 150, 0);
}

esp_err_t status_led_signal_fail(void) {
    return status_led_blink(255, 0, 0, 3, 150, 150);
}
