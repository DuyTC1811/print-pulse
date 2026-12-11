//
// Created by duytran on 12/11/26.
//
// efuse_guard — CẤM ghi eFuse (ghi là VĨNH VIỄN, không đảo ngược được).
//
// File này không có code chạy: chỉ kiểm tra sdkconfig lúc biên dịch. Bật bất
// kỳ tuỳ chọn nào dưới đây (menuconfig, sdkconfig.*, sdkconfig.*.defaults) thì
// build DỪNG với #error.
//
// Lớp bảo vệ:
//   1. CONFIG_EFUSE_VIRTUAL=y bắt buộc: mọi thao tác ghi eFuse từ firmware
//      (app + bootloader) chỉ ghi vào bản sao trong RAM, không chạm chip.
//   2. Các tuỳ chọn mà ESP-IDF tự ghi eFuse khi khởi động / khi OTA bị cấm hẳn
//      (đề phòng ai đó tắt EFUSE_VIRTUAL).
//
// Board hiện tại ĐÃ bị ghi UART_PRINT_CONTROL = 0b11 (tắt log ROM trên UART0)
// do CONFIG_BOOT_ROM_LOG_ALWAYS_OFF ngày 2026-12-11. Không lặp lại.
//
// Không dùng espefuse burn_* / burn_key / burn_bit với board này. Lệnh
// "espefuse ... summary" chỉ ĐỌC, dùng được.
//

#include "sdkconfig.h"

// ---- Lớp 1: eFuse ảo ----------------------------------------------------------
#if !CONFIG_EFUSE_VIRTUAL
#error "CẤM GHI eFuse: phải bật CONFIG_EFUSE_VIRTUAL=y (mọi lệnh ghi eFuse chỉ vào RAM)"
#endif
#if CONFIG_EFUSE_VIRTUAL_KEEP_IN_FLASH
#error "CONFIG_EFUSE_VIRTUAL_KEEP_IN_FLASH cần partition efuse riêng, không dùng"
#endif

// ---- Lớp 2: tuỳ chọn tự ghi eFuse của ESP-IDF ---------------------------------
// Log ROM (efuse/src/esp_efuse_startup.c): ghi UART_PRINT_CONTROL lần boot đầu.
#if CONFIG_BOOT_ROM_LOG_ALWAYS_OFF || CONFIG_BOOT_ROM_LOG_ON_GPIO_LOW || CONFIG_BOOT_ROM_LOG_ON_GPIO_HIGH
#error "CẤM GHI eFuse: CONFIG_BOOT_ROM_LOG_* phải là ALWAYS_ON"
#endif

// Chế độ download của ROM (esp_efuse_startup.c): tắt / ép secure download.
#if CONFIG_SECURE_DISABLE_ROM_DL_MODE || CONFIG_SECURE_ENABLE_SECURE_ROM_DL_MODE
#error "CẤM GHI eFuse: CONFIG_SECURE_*_ROM_DL_MODE (có thể không nạp code được nữa)"
#endif

// Secure Boot (bootloader_support/secure_boot*, esp_security/init.c): ghi khoá + khoá chip.
#if CONFIG_SECURE_BOOT || CONFIG_SECURE_BOOT_V1_ENABLED || CONFIG_SECURE_BOOT_V2_ENABLED ||                          \
        CONFIG_SECURE_SIGNED_ON_UPDATE_NO_SECURE_BOOT
#error "CẤM GHI eFuse: Secure Boot ghi khoá vĩnh viễn vào eFuse"
#endif

// Mã hoá flash (bootloader_support/flash_encrypt*): sinh + ghi khoá, tăng bộ đếm.
#if CONFIG_SECURE_FLASH_ENC_ENABLED
#error "CẤM GHI eFuse: Flash Encryption ghi khoá vĩnh viễn vào eFuse"
#endif

// Chống rollback (bootloader_utility.c, esp_ota_ops.c): ghi secure_version.
#if CONFIG_BOOTLOADER_APP_ANTI_ROLLBACK
#error "CẤM GHI eFuse: CONFIG_BOOTLOADER_APP_ANTI_ROLLBACK ghi secure_version vào eFuse"
#endif

// Mã hoá NVS bằng HMAC (nvs_sec_provider.c): tự sinh + ghi khoá HMAC vào eFuse.
#if CONFIG_NVS_SEC_KEY_PROTECT_USING_HMAC
#error "CẤM GHI eFuse: CONFIG_NVS_SEC_KEY_PROTECT_USING_HMAC ghi khoá vào eFuse"
#endif

// TEE (bootloader_utility.c) có thể ghi eFuse cấu hình bảo mật.
#if CONFIG_SECURE_ENABLE_TEE
#error "CẤM GHI eFuse: CONFIG_SECURE_ENABLE_TEE"
#endif
