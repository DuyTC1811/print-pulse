# Component chính của print-pulse (PlatformIO + ESP-IDF dùng thư mục src/ làm component).
# Liệt kê nguồn tường minh thay vì GLOB: thêm file .c/.cpp mới thì thêm vào đây.

set(PULL_SRCS
        "pull/printer.c"
        "pull/snmp.c"
)

set(PUSH_SRCS
        "push/ingest.c"
)

set(UTIL_SRCS
        "util/json.c"
)

set(UI_SRCS
        "ui/status_led.c"
)

set(NET_SRCS
        "net/wifi.c"
        "net/wifi_prompt.c"
)

idf_component_register(
        SRCS
        "main.c"
        "efuse_guard.c"  # CẤM ghi eFuse: kiểm tra sdkconfig lúc build
        ${PULL_SRCS}
        ${PUSH_SRCS}
        ${NET_SRCS}
        ${UTIL_SRCS}
        ${UI_SRCS}
        INCLUDE_DIRS
        "."
        "pull"
        "push"
        "net"
        "util"
        "ui"
        "${CMAKE_SOURCE_DIR}/include"
        PRIV_REQUIRES
        nvs_flash        # lưu cấu hình / bắt buộc cho Wi-Fi
        esp_wifi         # net/wifi
        esp_driver_uart  # net/wifi_prompt: đọc bàn phím qua cổng UART
        esp_driver_usb_serial_jtag # net/wifi_prompt: đọc bàn phím qua cổng USB
        esp_timer        # net/wifi: backoff khi thử lại
        esp_netif
        esp_event
        lwip             # socket UDP cho SNMP (pull/snmp)
        esp_http_client  # gửi dữ liệu lên server (push/ingest)
        esp-tls
        esp_driver_rmt   # ui/status_led: LED WS2812 trên board
        mbedtls          # esp_crt_bundle: xác minh cert HTTPS (push/ingest)
)

target_compile_options(${COMPONENT_LIB} PRIVATE
        -Wall
        -Wextra
)
