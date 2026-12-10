//
// Created by duytran on 12/7/26.
//
// Trình kết nối Wi-Fi STA. Xem wifi.h để biết API và danh sách log.
//
// Quy ước log (tag "net.wifi"):
//   I  — bước bình thường, kết nối/nhận IP thành công
//   W  — rớt kết nối, thử lại, mất IP, tín hiệu yếu
//   E  — lỗi API ESP-IDF, hết số lần thử, timeout, cấu hình sai
//   D  — chi tiết từng bước init/deinit, chuyển trạng thái
// Mật khẩu KHÔNG bao giờ được log, chỉ log độ dài.
//
// Quản lý bộ nhớ / tài nguyên:
//   Module KHÔNG gọi malloc trực tiếp. Các tài nguyên cấp phát động gián tiếp
//   (event group, esp_timer, esp_netif, driver Wi-Fi, 2 event handler instance)
//   đều được giữ handle trong biến static và được giải phóng bởi
//   wifi_release_all():
//     - khi net_wifi_init() lỗi giữa chừng (không rò phần đã tạo)
//     - khi gọi net_wifi_deinit()
//   Mỗi handle được đặt lại NULL sau khi giải phóng nên gọi lại nhiều lần vẫn
//   an toàn. Không dùng heap khi đang kết nối/thử lại: wifi_config_t nằm trên
//   stack, chuỗi SSID từ event được in bằng "%.*s" (không copy).
//

#include "wifi.h"

#include <inttypes.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"

#include "secrets.h"

#ifndef PP_WIFI_SSID
#define PP_WIFI_SSID ""
#endif
#ifndef PP_WIFI_PASSWORD
#define PP_WIFI_PASSWORD ""
#endif

#define WIFI_SSID_MAX 32
#define WIFI_PASS_MAX 64
#define WIFI_PASS_MIN 8
#define WIFI_WEAK_RSSI (-80)

static const char* TAG = "[net.wifi]";

#define BIT_CONNECTED BIT0
#define BIT_FAILED BIT1

// ---- Tài nguyên (giải phóng trong wifi_release_all) -------------------------
static EventGroupHandle_t s_events = nullptr;
static esp_timer_handle_t s_retry_timer = nullptr;
static esp_netif_t* s_netif = nullptr;
static esp_event_handler_instance_t s_wifi_handler = NULL;
static esp_event_handler_instance_t s_ip_handler = NULL;
static bool s_driver_inited = false; // esp_wifi_init() đã thành công

// ---- Trạng thái (truy cập từ nhiều task: event loop, esp_timer, caller)
// ------
static _Atomic int s_state = NET_WIFI_STATE_UNINIT;
static _Atomic uint8_t s_last_reason = 0;
static _Atomic uint32_t s_retry = 0; // số lần thử lại liên tiếp hiện tại
static _Atomic bool s_ever_connected = false; // đã từng có IP trong phiên connect này
static _Atomic bool s_user_stop = false; // người dùng gọi net_wifi_disconnect()
static _Atomic bool s_started = false; // esp_wifi_start() đã chạy

static _Atomic int64_t s_attempt_start_us = 0; // bắt đầu lần thử hiện tại
static _Atomic int64_t s_connected_at_us = 0; // thời điểm có IP

// Chạy expr; lỗi thì log và nhảy tới nhãn `fail` (để dọn tài nguyên).
#define WIFI_STEP_GOTO(expr, what)                                                                                     \
    do {                                                                                                               \
        err = (expr);                                                                                                  \
        if (err != ESP_OK) {                                                                                           \
            ESP_LOGE(TAG, "%s thất bại: %s (0x%x)", (what), esp_err_to_name(err), err);                                \
            goto fail;                                                                                                 \
        }                                                                                                              \
        ESP_LOGD(TAG, "%s: OK", (what));                                                                               \
    } while (0)

// Log lỗi khi dọn dẹp nhưng vẫn tiếp tục dọn phần còn lại.
#define WIFI_RELEASE(expr, what)                                                                                       \
    do {                                                                                                               \
        esp_err_t _e = (expr);                                                                                         \
        if (_e != ESP_OK) {                                                                                            \
            ESP_LOGW(TAG, "Dọn dẹp: %s lỗi: %s (0x%x)", (what), esp_err_to_name(_e), _e);                              \
        } else {                                                                                                       \
            ESP_LOGD(TAG, "Dọn dẹp: %s OK", (what));                                                                   \
        }                                                                                                              \
    } while (0)

// ---- Tiện ích ---------------------------------------------------------------

static void set_state(net_wifi_state_t next) {
    net_wifi_state_t prev = (net_wifi_state_t) atomic_exchange(&s_state, (int) next);
    if (prev != next) {
        ESP_LOGD(TAG, "state: %s -> %s", net_wifi_state_str(prev), net_wifi_state_str(next));
    }
}

static net_wifi_state_t get_state(void) {
    return (net_wifi_state_t) atomic_load(&s_state);
}

static int ssid_len_clamp(const uint8_t len) {
    return len > WIFI_SSID_MAX ? WIFI_SSID_MAX : (int) len;
}

static int64_t elapsed_ms(const int64_t since_us) {
    return since_us ? (esp_timer_get_time() - since_us) / 1000 : 0;
}

static uint32_t backoff_ms(const uint32_t retry) {
    uint32_t ms = NET_WIFI_BACKOFF_MIN_MS;
    for (uint32_t i = 1; i < retry && ms < NET_WIFI_BACKOFF_MAX_MS; ++i) {
        ms *= 2;
    }
    return ms > NET_WIFI_BACKOFF_MAX_MS ? NET_WIFI_BACKOFF_MAX_MS : ms;
}

const char* net_wifi_authmode_str(uint8_t authmode) {
    switch (authmode) {
        case WIFI_AUTH_OPEN:
            return "OPEN";
        case WIFI_AUTH_WEP:
            return "WEP";
        case WIFI_AUTH_WPA_PSK:
            return "WPA-PSK";
        case WIFI_AUTH_WPA2_PSK:
            return "WPA2-PSK";
        case WIFI_AUTH_WPA_WPA2_PSK:
            return "WPA/WPA2-PSK";
        case WIFI_AUTH_WPA2_ENTERPRISE:
            return "WPA2-ENT";
        case WIFI_AUTH_WPA3_PSK:
            return "WPA3-PSK";
        case WIFI_AUTH_WPA2_WPA3_PSK:
            return "WPA2/WPA3-PSK";
        case WIFI_AUTH_WAPI_PSK:
            return "WAPI-PSK";
        case WIFI_AUTH_OWE:
            return "OWE";
        case WIFI_AUTH_WPA3_ENT_192:
            return "WPA3-ENT-192";
        case WIFI_AUTH_DPP:
            return "DPP";
        case WIFI_AUTH_WPA3_ENTERPRISE:
            return "WPA3-ENT";
        case WIFI_AUTH_WPA2_WPA3_ENTERPRISE:
            return "WPA2/WPA3-ENT";
        case WIFI_AUTH_WPA_ENTERPRISE:
            return "WPA-ENT";
        default:
            return "UNKNOWN";
    }
}

// Gợi ý nguyên nhân thường gặp theo mã lý do, giúp đọc log nhanh hơn.
const char* net_wifi_reason_hint(const uint8_t reason) {
    switch (reason) {
        case WIFI_REASON_AUTH_EXPIRE:
        case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
        case WIFI_REASON_HANDSHAKE_TIMEOUT:
        case WIFI_REASON_AUTH_FAIL:
        case WIFI_REASON_802_1X_AUTH_FAILED:
        case WIFI_REASON_MIC_FAILURE:
            return "nhiều khả năng SAI MẬT KHẨU hoặc AP từ chối xác thực";
        case WIFI_REASON_NO_AP_FOUND:
            return "không thấy AP: sai SSID, AP tắt, ngoài vùng phủ, hoặc AP chỉ phát "
                   "5GHz (ESP32-S3 chỉ hỗ trợ 2.4GHz)";
        case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
        case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
            return "có AP nhưng chuẩn bảo mật không khớp ngưỡng authmode (vd AP dùng "
                   "WEP/WPA cũ)";
        case WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD:
            return "có AP nhưng tín hiệu dưới ngưỡng RSSI";
        case WIFI_REASON_BEACON_TIMEOUT:
            return "mất beacon: tín hiệu yếu hoặc AP vừa khởi động lại";
        case WIFI_REASON_ASSOC_TOOMANY:
            return "AP đã đầy client";
        case WIFI_REASON_ASSOC_FAIL:
        case WIFI_REASON_CONNECTION_FAIL:
            return "AP từ chối association (lọc MAC, đầy client, nhiễu)";
        case WIFI_REASON_ASSOC_LEAVE:
            return "thiết bị chủ động rời mạng";
        case WIFI_REASON_AUTH_LEAVE:
        case WIFI_REASON_DISASSOC_DUE_TO_INACTIVITY:
        case WIFI_REASON_AP_INITIATED:
            return "AP chủ động ngắt client";
        default:
            return "-";
    }
}

// Dừng retry timer (nếu đang chạy). ESP_ERR_INVALID_STATE = timer không chạy:
// bình thường.
static void retry_timer_stop(void) {
    if (!s_retry_timer) {
        return;
    }
    esp_err_t e = esp_timer_stop(s_retry_timer);
    if (e != ESP_OK && e != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "esp_timer_stop(retry) lỗi: %s", esp_err_to_name(e));
    }
}

static void fail_session(const char* why, const uint8_t reason) {
    ESP_LOGE(TAG,
             "Kết nối THẤT BẠI sau %d lần thử (%s), dừng thử lại. Lý do cuối: %u "
             "(%s) — gợi ý: %s",
             NET_WIFI_MAX_RETRY, why, reason, net_wifi_reason_str(reason), net_wifi_reason_hint(reason));
    set_state(NET_WIFI_STATE_FAILED);
    if (s_events) {
        xEventGroupSetBits(s_events, BIT_FAILED);
    }
}

static void do_connect(const char* why);

// Lên lịch thử lại; trả false nếu đã hết số lần thử (phiên đầu).
static bool schedule_retry(const uint8_t reason, const char* why) {
    const uint32_t n = atomic_fetch_add(&s_retry, 1) + 1;
    if (!atomic_load(&s_ever_connected) && n > NET_WIFI_MAX_RETRY) {
        fail_session(why, reason);
        return false;
    }

    uint32_t delay = backoff_ms(n);
    if (atomic_load(&s_ever_connected)) {
        ESP_LOGW(TAG, "Tự kết nối lại sau %" PRIu32 " ms (lần thử lại %" PRIu32 ")", delay, n);
    } else {
        ESP_LOGW(TAG, "Thử lại sau %" PRIu32 " ms (%" PRIu32 "/%d)", delay, n, NET_WIFI_MAX_RETRY);
    }

    retry_timer_stop();
    esp_err_t err = esp_timer_start_once(s_retry_timer, (uint64_t) delay * 1000);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Không lên lịch retry được: %s (0x%x)", esp_err_to_name(err), err);
        return false;
    }
    return true;
}

static void do_connect(const char* why) {
    atomic_store(&s_attempt_start_us, esp_timer_get_time());
    ESP_LOGI(TAG, "BẮT ĐẦU KẾT NỐI (%s), lần thử %" PRIu32, why, atomic_load(&s_retry) + 1);

    esp_err_t err = esp_wifi_connect();
    if (err != ESP_OK) {
        // Sẽ không có DISCONNECTED event, nên tự lên lịch thử lại.
        ESP_LOGE(TAG, "esp_wifi_connect() lỗi: %s (0x%x)", esp_err_to_name(err), err);
        schedule_retry(atomic_load(&s_last_reason), "esp_wifi_connect lỗi");
    }
}

static void retry_timer_cb(void* arg) {
    (void) arg;
    if (atomic_load(&s_user_stop) || get_state() == NET_WIFI_STATE_UNINIT) {
        ESP_LOGD(TAG, "Bỏ qua retry (đã ngắt theo yêu cầu hoặc đã deinit)");
        return;
    }
    do_connect("retry");
}

// ---- Event handlers ---------------------------------------------------------

static void on_disconnected(const wifi_event_sta_disconnected_t* ev) {
    if (!ev) {
        ESP_LOGE(TAG, "STA_DISCONNECTED với event data NULL");
        return;
    }
    atomic_store(&s_last_reason, ev->reason);
    int slen = ssid_len_clamp(ev->ssid_len);

    if (atomic_load(&s_user_stop)) {
        ESP_LOGI(TAG, "Đã ngắt kết nối khỏi \"%.*s\" theo yêu cầu (reason=%u %s)", slen, (const char*) ev->ssid,
                 ev->reason, net_wifi_reason_str(ev->reason));
        set_state(NET_WIFI_STATE_STOPPED);
        return;
    }

    if (get_state() == NET_WIFI_STATE_CONNECTED) {
        ESP_LOGW(TAG,
                 "MẤT KẾT NỐI \"%.*s\" bssid=" MACSTR " reason=%u (%s) rssi=%d dBm, đã giữ kết nối %lld s — gợi ý: %s",
                 slen, (const char*) ev->ssid, MAC2STR(ev->bssid), ev->reason, net_wifi_reason_str(ev->reason),
                 ev->rssi, (long long) (elapsed_ms(atomic_load(&s_connected_at_us)) / 1000),
                 net_wifi_reason_hint(ev->reason));
        atomic_store(&s_retry, 0);
        xEventGroupClearBits(s_events, BIT_CONNECTED);
    } else {
        ESP_LOGW(TAG,
                 "Kết nối THẤT BẠI tới \"%.*s\" (lần %" PRIu32 ", sau %lld ms) reason=%u (%s) rssi=%d dBm — gợi ý: %s",
                 slen, (const char*) ev->ssid, atomic_load(&s_retry) + 1,
                 (long long) elapsed_ms(atomic_load(&s_attempt_start_us)), ev->reason, net_wifi_reason_str(ev->reason),
                 ev->rssi, net_wifi_reason_hint(ev->reason));
    }

    if (get_state() == NET_WIFI_STATE_FAILED) {
        return; // phiên đã kết thúc
    }
    set_state(NET_WIFI_STATE_CONNECTING);
    if (!schedule_retry(ev->reason, "hết số lần thử") && get_state() != NET_WIFI_STATE_FAILED) {
        // Không đặt được timer: thử lại ngay để không bị kẹt.
        do_connect("retry-now");
    }
}

static void wifi_event_handler(void* arg, esp_event_base_t base, int32_t id, void* data) {
    (void) arg;
    (void) base;
    switch (id) {
        case WIFI_EVENT_STA_START:
            ESP_LOGI(TAG, "Wi-Fi STA đã khởi động");
            atomic_store(&s_started, true);
            if (!atomic_load(&s_user_stop) && get_state() == NET_WIFI_STATE_CONNECTING) {
                do_connect("start");
            }
            break;

        case WIFI_EVENT_STA_STOP:
            ESP_LOGI(TAG, "Wi-Fi STA đã dừng");
            atomic_store(&s_started, false);
            break;

        case WIFI_EVENT_STA_CONNECTED: {
            const wifi_event_sta_connected_t* ev = (const wifi_event_sta_connected_t*) data;
            if (!ev) {
                ESP_LOGE(TAG, "STA_CONNECTED với event data NULL");
                break;
            }
            ESP_LOGI(TAG,
                     "Đã liên kết AP \"%.*s\" bssid=" MACSTR
                     " kênh=%u bảo mật=%s aid=%u (sau %lld ms), đang chờ DHCP...",
                     ssid_len_clamp(ev->ssid_len), (const char*) ev->ssid, MAC2STR(ev->bssid), ev->channel,
                     net_wifi_authmode_str(ev->authmode), ev->aid,
                     (long long) elapsed_ms(atomic_load(&s_attempt_start_us)));
            break;
        }

        case WIFI_EVENT_STA_DISCONNECTED:
            on_disconnected((const wifi_event_sta_disconnected_t*) data);
            break;

        case WIFI_EVENT_STA_BEACON_TIMEOUT:
            ESP_LOGW(TAG, "Beacon timeout — tín hiệu yếu hoặc AP không phản hồi");
            break;

        case WIFI_EVENT_SCAN_DONE: {
            const wifi_event_sta_scan_done_t* ev = (const wifi_event_sta_scan_done_t*) data;
            if (ev) {
                ESP_LOGD(TAG, "SCAN_DONE status=%" PRIu32 " (%s) số AP=%u", ev->status, ev->status == 0 ? "OK" : "LỖI",
                         ev->number);
            }
            break;
        }

        default:
            ESP_LOGD(TAG, "WIFI_EVENT id=%" PRId32, id);
            break;
    }
}

static void ip_event_handler(void* arg, esp_event_base_t base, int32_t id, void* data) {
    (void) arg;
    (void) base;
    switch (id) {
        case IP_EVENT_STA_GOT_IP: {
            const ip_event_got_ip_t* ev = (const ip_event_got_ip_t*) data;
            if (!ev) {
                ESP_LOGE(TAG, "STA_GOT_IP với event data NULL");
                break;
            }
            wifi_ap_record_t ap;
            memset(&ap, 0, sizeof(ap));
            int rssi = 0;
            esp_err_t e = esp_wifi_sta_get_ap_info(&ap);
            if (e == ESP_OK) {
                rssi = (int) ap.rssi;
            } else {
                ESP_LOGW(TAG, "esp_wifi_sta_get_ap_info lỗi: %s", esp_err_to_name(e));
            }

            ESP_LOGI(TAG,
                     "KẾT NỐI THÀNH CÔNG \"%.*s\" ip=" IPSTR " mask=" IPSTR " gw=" IPSTR
                     " rssi=%d dBm (sau %lld ms, %" PRIu32 " lần thử lại)%s",
                     (int) strnlen((const char*) ap.ssid, sizeof(ap.ssid)), (const char*) ap.ssid,
                     IP2STR(&ev->ip_info.ip), IP2STR(&ev->ip_info.netmask), IP2STR(&ev->ip_info.gw), rssi,
                     (long long) elapsed_ms(atomic_load(&s_attempt_start_us)), atomic_load(&s_retry),
                     ev->ip_changed ? " [IP thay đổi]" : "");
            if (rssi != 0 && rssi < WIFI_WEAK_RSSI) {
                ESP_LOGW(TAG, "Tín hiệu yếu (%d dBm), có thể rớt mạng thường xuyên", rssi);
            }
            retry_timer_stop();
            atomic_store(&s_retry, 0);
            atomic_store(&s_ever_connected, true);
            atomic_store(&s_connected_at_us, esp_timer_get_time());
            set_state(NET_WIFI_STATE_CONNECTED);
            xEventGroupClearBits(s_events, BIT_FAILED);
            xEventGroupSetBits(s_events, BIT_CONNECTED);
            break;
        }

        case IP_EVENT_STA_LOST_IP:
            ESP_LOGW(TAG, "MẤT IP (DHCP lease hết hạn hoặc rớt mạng quá lâu)");
            xEventGroupClearBits(s_events, BIT_CONNECTED);
            if (get_state() == NET_WIFI_STATE_CONNECTED) {
                set_state(NET_WIFI_STATE_CONNECTING);
            }
            break;

        default:
            ESP_LOGD(TAG, "IP_EVENT id=%" PRId32, id);
            break;
    }
}

// ---- Giải phóng tài nguyên --------------------------------------------------

// Giải phóng mọi thứ đã tạo, theo thứ tự ngược với lúc tạo.
// An toàn khi gọi với bất kỳ tập con tài nguyên nào (init lỗi giữa chừng).
static void wifi_release_all(void) {
    // 1. Gỡ handler trước để không còn callback nào chạm vào tài nguyên sắp xoá.
    if (s_ip_handler) {
        WIFI_RELEASE(esp_event_handler_instance_unregister(IP_EVENT, ESP_EVENT_ANY_ID, s_ip_handler),
                     "gỡ IP_EVENT handler");
        s_ip_handler = NULL;
    }
    if (s_wifi_handler) {
        WIFI_RELEASE(esp_event_handler_instance_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, s_wifi_handler),
                     "gỡ WIFI_EVENT handler");
        s_wifi_handler = NULL;
    }

    // 2. Timer retry.
    if (s_retry_timer) {
        retry_timer_stop();
        WIFI_RELEASE(esp_timer_delete(s_retry_timer), "esp_timer_delete(retry)");
        s_retry_timer = nullptr;
    }

    // 3. Driver Wi-Fi (phải stop trước khi deinit).
    if (s_driver_inited) {
        esp_err_t e = esp_wifi_stop();
        if (e != ESP_OK && e != ESP_ERR_WIFI_NOT_STARTED && e != ESP_ERR_WIFI_NOT_INIT) {
            ESP_LOGW(TAG, "Dọn dẹp: esp_wifi_stop lỗi: %s (0x%x)", esp_err_to_name(e), e);
        }
        WIFI_RELEASE(esp_wifi_deinit(), "esp_wifi_deinit");
        s_driver_inited = false;
    }
    atomic_store(&s_started, false);

    // 4. Netif STA (sau khi driver đã deinit).
    if (s_netif) {
        esp_netif_destroy_default_wifi(s_netif);
        ESP_LOGD(TAG, "Dọn dẹp: esp_netif_destroy_default_wifi OK");
        s_netif = nullptr;
    }

    // 5. Event group.
    if (s_events) {
        vEventGroupDelete(s_events);
        ESP_LOGD(TAG, "Dọn dẹp: vEventGroupDelete OK");
        s_events = nullptr;
    }
    // Không xoá default event loop và không gọi esp_netif_deinit: dùng chung với
    // module khác.
}

// ---- API công khai ----------------------------------------------------------

const char* net_wifi_state_str(net_wifi_state_t state) {
    switch (state) {
        case NET_WIFI_STATE_UNINIT:
            return "UNINIT";
        case NET_WIFI_STATE_IDLE:
            return "IDLE";
        case NET_WIFI_STATE_CONNECTING:
            return "CONNECTING";
        case NET_WIFI_STATE_CONNECTED:
            return "CONNECTED";
        case NET_WIFI_STATE_FAILED:
            return "FAILED";
        case NET_WIFI_STATE_STOPPED:
            return "STOPPED";
        default:
            return "?";
    }
}

const char* net_wifi_reason_str(const uint8_t reason) {
#define R(name)                                                                                                        \
    case WIFI_REASON_##name:                                                                                           \
        return #name
    switch (reason) {
        case 0:
            return "NONE";
            R(UNSPECIFIED);
            R(AUTH_EXPIRE);
            R(AUTH_LEAVE);
            R(DISASSOC_DUE_TO_INACTIVITY);
            R(ASSOC_TOOMANY);
            R(CLASS2_FRAME_FROM_NONAUTH_STA);
            R(CLASS3_FRAME_FROM_NONASSOC_STA);
            R(ASSOC_LEAVE);
            R(ASSOC_NOT_AUTHED);
            R(DISASSOC_PWRCAP_BAD);
            R(DISASSOC_SUPCHAN_BAD);
            R(BSS_TRANSITION_DISASSOC);
            R(IE_INVALID);
            R(MIC_FAILURE);
            R(4WAY_HANDSHAKE_TIMEOUT);
            R(GROUP_KEY_UPDATE_TIMEOUT);
            R(IE_IN_4WAY_DIFFERS);
            R(GROUP_CIPHER_INVALID);
            R(PAIRWISE_CIPHER_INVALID);
            R(AKMP_INVALID);
            R(UNSUPP_RSN_IE_VERSION);
            R(INVALID_RSN_IE_CAP);
            R(802_1X_AUTH_FAILED);
            R(CIPHER_SUITE_REJECTED);
            R(TDLS_PEER_UNREACHABLE);
            R(TDLS_UNSPECIFIED);
            R(SSP_REQUESTED_DISASSOC);
            R(NO_SSP_ROAMING_AGREEMENT);
            R(BAD_CIPHER_OR_AKM);
            R(NOT_AUTHORIZED_THIS_LOCATION);
            R(SERVICE_CHANGE_PERCLUDES_TS);
            R(UNSPECIFIED_QOS);
            R(NOT_ENOUGH_BANDWIDTH);
            R(MISSING_ACKS);
            R(EXCEEDED_TXOP);
            R(STA_LEAVING);
            R(END_BA);
            R(UNKNOWN_BA);
            R(TIMEOUT);
            R(PEER_INITIATED);
            R(AP_INITIATED);
            R(INVALID_FT_ACTION_FRAME_COUNT);
            R(INVALID_PMKID);
            R(INVALID_MDE);
            R(INVALID_FTE);
            R(TRANSMISSION_LINK_ESTABLISH_FAILED);
            R(ALTERATIVE_CHANNEL_OCCUPIED);
            R(BEACON_TIMEOUT);
            R(NO_AP_FOUND);
            R(AUTH_FAIL);
            R(ASSOC_FAIL);
            R(HANDSHAKE_TIMEOUT);
            R(CONNECTION_FAIL);
            R(AP_TSF_RESET);
            R(ROAMING);
            R(ASSOC_COMEBACK_TIME_TOO_LONG);
            R(SA_QUERY_TIMEOUT);
            R(NO_AP_FOUND_W_COMPATIBLE_SECURITY);
            R(NO_AP_FOUND_IN_AUTHMODE_THRESHOLD);
            R(NO_AP_FOUND_IN_RSSI_THRESHOLD);
        default:
            return "UNKNOWN_REASON";
    }
#undef R
}

esp_err_t net_wifi_init(void) {
    if (get_state() != NET_WIFI_STATE_UNINIT) {
        ESP_LOGW(TAG, "net_wifi_init() gọi lại khi đã init (state=%s), bỏ qua", net_wifi_state_str(get_state()));
        return ESP_OK;
    }
    ESP_LOGI(TAG, "Khởi tạo Wi-Fi STA... (heap trống: %" PRIu32 " bytes)", esp_get_free_heap_size());

    esp_err_t err = ESP_OK;

    s_events = xEventGroupCreate();
    if (!s_events) {
        ESP_LOGE(TAG, "xEventGroupCreate thất bại (hết bộ nhớ)");
        err = ESP_ERR_NO_MEM;
        goto fail;
    }

    const esp_timer_create_args_t timer_args = {
            .callback = &retry_timer_cb,
            .arg = NULL,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "wifi_retry",
            .skip_unhandled_events = true,
    };
    WIFI_STEP_GOTO(esp_timer_create(&timer_args, &s_retry_timer), "esp_timer_create(retry)");
    WIFI_STEP_GOTO(esp_netif_init(), "esp_netif_init");

    err = esp_event_loop_create_default();
    if (err == ESP_ERR_INVALID_STATE) {
        ESP_LOGD(TAG, "Default event loop đã tồn tại, dùng lại");
        err = ESP_OK;
    } else if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_event_loop_create_default thất bại: %s (0x%x)", esp_err_to_name(err), err);
        goto fail;
    }

    s_netif = esp_netif_create_default_wifi_sta();
    if (!s_netif) {
        ESP_LOGE(TAG, "esp_netif_create_default_wifi_sta thất bại");
        err = ESP_FAIL;
        goto fail;
    }

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    WIFI_STEP_GOTO(esp_wifi_init(&cfg), "esp_wifi_init");
    s_driver_inited = true;

    WIFI_STEP_GOTO(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL,
                                                       &s_wifi_handler),
                   "đăng ký WIFI_EVENT handler");
    WIFI_STEP_GOTO(
            esp_event_handler_instance_register(IP_EVENT, ESP_EVENT_ANY_ID, &ip_event_handler, NULL, &s_ip_handler),
            "đăng ký IP_EVENT handler");
    // Cấu hình lấy từ secrets.h mỗi lần boot, không cần lưu vào NVS.
    WIFI_STEP_GOTO(esp_wifi_set_storage(WIFI_STORAGE_RAM), "esp_wifi_set_storage(RAM)");
    WIFI_STEP_GOTO(esp_wifi_set_mode(WIFI_MODE_STA), "esp_wifi_set_mode(STA)");

    uint8_t mac[6] = {0};
    if (esp_wifi_get_mac(WIFI_IF_STA, mac) == ESP_OK) {
        ESP_LOGI(TAG, "Khởi tạo xong, STA MAC=" MACSTR " (heap trống: %" PRIu32 " bytes)", MAC2STR(mac),
                 esp_get_free_heap_size());
    } else {
        ESP_LOGI(TAG, "Khởi tạo xong (heap trống: %" PRIu32 " bytes)", esp_get_free_heap_size());
    }
    set_state(NET_WIFI_STATE_IDLE);
    return ESP_OK;

fail:
    ESP_LOGE(TAG, "Khởi tạo Wi-Fi THẤT BẠI (%s), đang giải phóng tài nguyên đã tạo", esp_err_to_name(err));
    wifi_release_all();
    set_state(NET_WIFI_STATE_UNINIT);
    return err;
}

esp_err_t net_wifi_deinit(void) {
    if (get_state() == NET_WIFI_STATE_UNINIT) {
        ESP_LOGW(TAG, "net_wifi_deinit() khi chưa init, bỏ qua");
        return ESP_OK;
    }
    ESP_LOGI(TAG, "Giải phóng Wi-Fi (state=%s, heap trống trước: %" PRIu32 " bytes)", net_wifi_state_str(get_state()),
             esp_get_free_heap_size());

    atomic_store(&s_user_stop, true); // chặn retry/auto-reconnect trong lúc dọn
    set_state(NET_WIFI_STATE_UNINIT);
    wifi_release_all();

    atomic_store(&s_retry, 0);
    atomic_store(&s_ever_connected, false);
    atomic_store(&s_last_reason, 0);
    ESP_LOGI(TAG, "Đã giải phóng Wi-Fi (heap trống sau: %" PRIu32 " bytes)", esp_get_free_heap_size());
    return ESP_OK;
}

esp_err_t net_wifi_connect(const char* ssid, const char* password, uint32_t timeout_ms) {
    if (get_state() == NET_WIFI_STATE_UNINIT) {
        ESP_LOGE(TAG, "net_wifi_connect() gọi trước net_wifi_init()");
        return ESP_ERR_INVALID_STATE;
    }
    if (get_state() == NET_WIFI_STATE_CONNECTED) {
        ESP_LOGI(TAG, "Đã kết nối sẵn, bỏ qua net_wifi_connect()");
        return ESP_OK;
    }

    if (!ssid) {
        ssid = PP_WIFI_SSID;
    }
    if (!password) {
        password = PP_WIFI_PASSWORD;
    }

    // strnlen: không đọc quá giới hạn nếu chuỗi truyền vào không kết thúc NUL
    // đúng.
    size_t ssid_len = strnlen(ssid, WIFI_SSID_MAX + 1);
    size_t pass_len = strnlen(password, WIFI_PASS_MAX + 1);
    if (ssid_len == 0) {
        ESP_LOGE(TAG, "SSID rỗng — điền PP_WIFI_SSID trong include/secrets.h");
        return ESP_ERR_INVALID_ARG;
    }
    if (ssid_len > WIFI_SSID_MAX) {
        ESP_LOGE(TAG, "SSID quá dài (> %d ký tự)", WIFI_SSID_MAX);
        return ESP_ERR_INVALID_ARG;
    }
    if (pass_len > WIFI_PASS_MAX || (pass_len > 0 && pass_len < WIFI_PASS_MIN)) {
        ESP_LOGE(TAG, "Mật khẩu dài %u ký tự, WPA yêu cầu %d..%d (hoặc rỗng cho mạng mở)", (unsigned) pass_len,
                 WIFI_PASS_MIN, WIFI_PASS_MAX);
        return ESP_ERR_INVALID_ARG;
    }

    // Trên stack, kích thước cố định; memcpy đã giới hạn bởi kiểm tra ở trên.
    wifi_config_t wc;
    memset(&wc, 0, sizeof(wc));
    memcpy(wc.sta.ssid, ssid, ssid_len);
    memcpy(wc.sta.password, password, pass_len);
    wc.sta.threshold.authmode = pass_len ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    wc.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH; // cho phép cả WPA3
    wc.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    wc.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;

    ESP_LOGI(TAG,
             "ĐANG KẾT NỐI TỚI SSID=\"%s\" (mật khẩu %u ký tự, authmode tối thiểu=%s, "
             "timeout=%" PRIu32 " ms, tối đa %d lần thử)",
             ssid, (unsigned) pass_len, net_wifi_authmode_str(wc.sta.threshold.authmode), timeout_ms,
             NET_WIFI_MAX_RETRY);

    // Reset trạng thái cho phiên kết nối mới.
    retry_timer_stop();
    atomic_store(&s_user_stop, false);
    atomic_store(&s_ever_connected, false);
    atomic_store(&s_retry, 0);
    atomic_store(&s_last_reason, 0);
    xEventGroupClearBits(s_events, BIT_CONNECTED | BIT_FAILED);

    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &wc);
    memset(&wc, 0, sizeof(wc)); // xoá mật khẩu khỏi stack
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_set_config thất bại: %s (0x%x)", esp_err_to_name(err), err);
        return err;
    }
    set_state(NET_WIFI_STATE_CONNECTING);

    if (!atomic_load(&s_started)) {
        // esp_wifi_connect() sẽ được gọi trong WIFI_EVENT_STA_START.
        err = esp_wifi_start();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_wifi_start thất bại: %s (0x%x)", esp_err_to_name(err), err);
            set_state(NET_WIFI_STATE_FAILED);
            return err;
        }
    } else {
        do_connect("connect");
    }

    TickType_t wait = timeout_ms ? pdMS_TO_TICKS(timeout_ms) : portMAX_DELAY;
    int64_t t0 = esp_timer_get_time();
    EventBits_t bits = xEventGroupWaitBits(s_events, BIT_CONNECTED | BIT_FAILED, pdFALSE, pdFALSE, wait);

    if (bits & BIT_CONNECTED) {
        ESP_LOGI(TAG, "net_wifi_connect(): OK sau %lld ms", (long long) elapsed_ms(t0));
        return ESP_OK;
    }
    uint8_t reason = atomic_load(&s_last_reason);
    if (bits & BIT_FAILED) {
        ESP_LOGE(TAG,
                 "net_wifi_connect(): THẤT BẠI sau %lld ms, lý do cuối=%u (%s) — "
                 "gợi ý: %s",
                 (long long) elapsed_ms(t0), reason, net_wifi_reason_str(reason), net_wifi_reason_hint(reason));
        return ESP_FAIL;
    }
    ESP_LOGE(TAG,
             "net_wifi_connect(): TIMEOUT sau %" PRIu32 " ms (đã thử %" PRIu32
             " lần, lý do cuối=%u %s), vẫn tiếp tục thử trong nền",
             timeout_ms, atomic_load(&s_retry), reason, net_wifi_reason_str(reason));
    return ESP_ERR_TIMEOUT;
}

esp_err_t net_wifi_disconnect(void) {
    if (get_state() == NET_WIFI_STATE_UNINIT) {
        ESP_LOGE(TAG, "net_wifi_disconnect() gọi trước net_wifi_init()");
        return ESP_ERR_INVALID_STATE;
    }
    ESP_LOGI(TAG, "Ngắt kết nối theo yêu cầu (state=%s)", net_wifi_state_str(get_state()));
    atomic_store(&s_user_stop, true);
    retry_timer_stop();
    xEventGroupClearBits(s_events, BIT_CONNECTED);

    esp_err_t err = esp_wifi_disconnect();
    if (err == ESP_ERR_WIFI_NOT_STARTED) {
        ESP_LOGD(TAG, "Wi-Fi chưa start, không có gì để ngắt");
        err = ESP_OK;
    } else if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_disconnect thất bại: %s (0x%x)", esp_err_to_name(err), err);
        return err;
    }
    set_state(NET_WIFI_STATE_STOPPED);
    return ESP_OK;
}

bool net_wifi_is_connected(void) {
    return get_state() == NET_WIFI_STATE_CONNECTED;
}

net_wifi_state_t net_wifi_get_state(void) {
    return get_state();
}

uint8_t net_wifi_last_disconnect_reason(void) {
    return atomic_load(&s_last_reason);
}

/* ---- Quét mạng ------------------------------------------------------------ */

/* Giới hạn số bản ghi lấy từ driver (mỗi bản ghi ~80 byte, cấp phát tạm). */
#define WIFI_SCAN_FETCH_MAX 64

static bool authmode_need_password(wifi_auth_mode_t m) {
    return m != WIFI_AUTH_OPEN && m != WIFI_AUTH_OWE;
}

static bool authmode_supported(wifi_auth_mode_t m) {
    switch (m) {
        case WIFI_AUTH_WPA2_ENTERPRISE:
        case WIFI_AUTH_WPA3_ENTERPRISE:
        case WIFI_AUTH_WPA2_WPA3_ENTERPRISE:
        case WIFI_AUTH_WPA3_ENT_192:
        case WIFI_AUTH_WPA_ENTERPRISE:
        case WIFI_AUTH_WAPI_PSK:
        case WIFI_AUTH_DPP:
        case WIFI_AUTH_UNKNOWN:
            return false; /* cần cấu hình riêng (user/cert...), chưa hỗ trợ */
        default:
            return true;
    }
}

esp_err_t net_wifi_scan(net_wifi_ap_t* out, uint16_t max, uint16_t* count) {
    if (!out || !count || max == 0) {
        ESP_LOGE(TAG, "net_wifi_scan(): tham số không hợp lệ (out=%p count=%p max=%u)", (void*) out, (void*) count,
                 max);
        return ESP_ERR_INVALID_ARG;
    }
    *count = 0;

    net_wifi_state_t st = get_state();
    if (st == NET_WIFI_STATE_UNINIT) {
        ESP_LOGE(TAG, "net_wifi_scan() gọi trước net_wifi_init()");
        return ESP_ERR_INVALID_STATE;
    }
    if (st == NET_WIFI_STATE_CONNECTING) {
        ESP_LOGE(TAG, "net_wifi_scan(): đang kết nối, không quét được — gọi "
                      "net_wifi_disconnect() trước");
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t err;
    if (!atomic_load(&s_started)) {
        err = esp_wifi_start();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_wifi_start (để quét) thất bại: %s (0x%x)", esp_err_to_name(err), err);
            return err;
        }
        atomic_store(&s_started, true);
    }

    ESP_LOGI(TAG, "Bắt đầu quét Wi-Fi...");
    int64_t t0 = esp_timer_get_time();
    err = esp_wifi_scan_start(nullptr, true); /* chặn tới khi quét xong */
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_scan_start thất bại: %s (0x%x)", esp_err_to_name(err), err);
        esp_wifi_clear_ap_list(); /* phòng trường hợp driver còn giữ danh sách */
        return err;
    }

    uint16_t total = 0;
    err = esp_wifi_scan_get_ap_num(&total);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_scan_get_ap_num thất bại: %s (0x%x)", esp_err_to_name(err), err);
        esp_wifi_clear_ap_list();
        return err;
    }
    if (total == 0) {
        ESP_LOGW(TAG, "Quét xong sau %lld ms: KHÔNG tìm thấy mạng nào", (long long) elapsed_ms(t0));
        esp_wifi_clear_ap_list();
        return ESP_OK;
    }

    uint16_t fetch = total > WIFI_SCAN_FETCH_MAX ? WIFI_SCAN_FETCH_MAX : total;
    wifi_ap_record_t* recs = calloc(fetch, sizeof(*recs));
    if (!recs) {
        ESP_LOGE(TAG,
                 "Không cấp phát được %u bytes cho kết quả quét (heap trống: "
                 "%" PRIu32 ")",
                 (unsigned) (fetch * sizeof(*recs)), esp_get_free_heap_size());
        esp_wifi_clear_ap_list(); /* giải phóng danh sách trong driver */
        return ESP_ERR_NO_MEM;
    }

    /* Hàm này giải phóng toàn bộ danh sách trong driver, kể cả khi fetch < total. */
    err = esp_wifi_scan_get_ap_records(&fetch, recs);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_scan_get_ap_records thất bại: %s (0x%x)", esp_err_to_name(err), err);
        free(recs);
        esp_wifi_clear_ap_list();
        return err;
    }

    /* Driver đã sắp xếp theo RSSI giảm dần: giữ bản mạnh nhất của mỗi SSID. */
    uint16_t hidden = 0, dup = 0, dropped = 0;
    for (uint16_t i = 0; i < fetch; ++i) {
        const wifi_ap_record_t* r = &recs[i];
        size_t len = strnlen((const char*) r->ssid, sizeof(r->ssid));
        if (len == 0) {
            ++hidden;
            continue;
        }
        bool seen = false;
        for (uint16_t j = 0; j < *count; ++j) {
            if (strncmp(out[j].ssid, (const char*) r->ssid, sizeof(out[j].ssid)) == 0) {
                seen = true;
                break;
            }
        }
        if (seen) {
            ++dup;
            continue;
        }
        if (*count >= max) {
            ++dropped;
            continue;
        }
        net_wifi_ap_t* a = &out[*count];
        memset(a, 0, sizeof(*a));
        if (len > NET_WIFI_SSID_MAX_LEN) {
            len = NET_WIFI_SSID_MAX_LEN;
        }
        memcpy(a->ssid, r->ssid, len);
        a->ssid[len] = '\0';
        a->rssi = r->rssi;
        a->channel = r->primary;
        a->authmode = (uint8_t) r->authmode;
        a->need_password = authmode_need_password(r->authmode);
        a->supported = authmode_supported(r->authmode);
        ESP_LOGD(TAG, "  AP \"%s\" bssid=" MACSTR " rssi=%d kênh=%u bảo mật=%s", a->ssid, MAC2STR(r->bssid), a->rssi,
                 a->channel, net_wifi_authmode_str(a->authmode));
        ++*count;
    }

    free(recs);
    recs = nullptr;

    ESP_LOGI(TAG,
             "Quét xong sau %lld ms: driver báo %u AP, hiển thị %u "
             "(ẩn SSID: %u, trùng SSID: %u, vượt giới hạn %u: %u)",
             (long long) elapsed_ms(t0), total, *count, hidden, dup, max, (unsigned) (dropped + (total - fetch)));
    return ESP_OK;
}
